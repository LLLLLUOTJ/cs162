#include "userprog/process.h"
#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/tss.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"


#define MAGIC 0x464c457f
// static struct semaphore temporary;
static thread_func start_process NO_RETURN;
static thread_func start_pthread NO_RETURN;
struct thread_args {
  unsigned magic;
  char* argv[128];
  int argc;
};

struct fork_args {
  struct thread* parent;
  struct semaphore* sema;
  struct intr_frame* if_copy;
};

// struct child_process {
//   struct list_elem elem;
//   pid_t pid;
//   int status;
//   struct semaphore wait_sema;
//   bool is_fork;
// };

struct pthread_args {
  unsigned magic;
  pthread_fun* fun;
  stub_fun* stub;
  void* arg;
  struct process* pcb; // PCB of the thread
};

static bool load(const char* file_name, void (**eip)(void), void** esp, struct thread_args* args);
static bool setup_thread(void (**eip)(void), void** esp, struct pthread_args* args);
static void do_iret(void* if_);


// static struct child_process* get_child_process(pid_t pid, struct thread* parent) {
//   struct list_elem* e;
//   struct child_process* child = NULL;

//   sema_down(&parent->child_lock);
//   for (e = list_begin(&parent->children); e != list_end(&parent->children); e = list_next(e)) {
//     child = list_entry(e, struct child_process, elem);
//     if (child->pid == pid) {
//       break;
//     }
//   }
//   sema_up(&parent->child_lock);
//   return child;
// }

/* Initializes user programs in the system by ensuring the main
   thread has a minimal PCB so that it can execute and wait for
   the first user process. Any additions to the PCB should be also
   initialized here if main needs those members */
void userprog_init(void) {
  struct thread* t = thread_current();
  bool success;

  /* Allocate process control block
     It is imoprtant that this is a call to calloc and not malloc,
     so that t->pcb->pagedir is guaranteed to be NULL (the kernel's
     page directory) when t->pcb is assigned, because a timer interrupt
     can come at any time and activate our pagedir */
  t->pcb = calloc(sizeof(struct process), 1);
  success = t->pcb != NULL;

  /* Kill the kernel if we did not succeed */
  ASSERT(success);
}

/* Starts a new thread running a user program loaded from
   FILENAME.  The new thread may be scheduled (and may even exit)
   before process_execute() returns.  Returns the new process's
   process id, or TID_ERROR if the thread cannot be created. */
pid_t process_execute(const char* file_name) {
  char* fn_copy;
  tid_t tid;

  // sema_init(&temporary, 0);
  /* Make a copy of FILE_NAME.
     Otherwise there's a race between the caller and load(). */
  fn_copy = palloc_get_page(0);
  if (fn_copy == NULL)
    return TID_ERROR;
  strlcpy(fn_copy, file_name, PGSIZE);

  struct thread_args* args = malloc(sizeof(struct thread_args));
  args->magic = MAGIC;
  args->argc = 0;
  char* token;
  /* arguments */ 
  char* save_ptr;

  while ((token = strtok_r(fn_copy, " ", &save_ptr)) != NULL) {
    args->argv[args->argc] = malloc(strlen(token) + 1);
    strlcpy(args->argv[args->argc], token, strlen(token) + 1);
    args->argc++;
    fn_copy = NULL;
  }
  
  // struct child_process* child = malloc(sizeof(struct child_process));
  // if (child == NULL) {
  //   free(args);
  //   return TID_ERROR;
  // }


  // delete those child_process members 
  // transfer them to the struct thread

  // memset(child, 0, sizeof(struct child_process));
  // sema_init(&child->wait_sema, 0);
  // child->status = -1; // -1 means not exited yet
  // child->is_fork = false;
  // thread_current()->child_lock is initialized to 1
  // struct thread* t = thread_current();
  // sema_down(&t->child_lock);
  // list_push_back(&t->children, &child->elem); // push to children list
  // sema_up(&t->child_lock);


  /* Create a new thread to execute FILE_NAME. */
  tid = thread_create(args->argv[0], PRI_DEFAULT, start_process, args); // start_process(aux)
  if (tid == TID_ERROR) {
    palloc_free_page(fn_copy);
    free(args);
    // free(child);
    return TID_ERROR;
  }
  // child->pid = tid;
  return tid;
}

/* A thread function that loads a user process and starts it
   running. */
static void start_process(void* file_name_) {
  struct thread_args* args = (struct thread_args*)file_name_;
  char* file_name = args->argv[0];
  struct thread* t = thread_current();
  struct intr_frame if_;
  bool success, pcb_success;

  /* Allocate process control block */
  struct process* new_pcb = malloc(sizeof(struct process));
  success = pcb_success = new_pcb != NULL;

  /* Initialize process control block */
  if (success) {
    // Ensure that timer_interrupt() -> schedule() -> process_activate()
    // does not try to activate our uninitialized pagedir
    new_pcb->pagedir = NULL;
    t->pcb = new_pcb;

    // Initialize the file descriptor table
    for (int i = 0; i < 128; i++) {
      new_pcb->fd_table[i] = NULL;
    }
    new_pcb->fd_count = 0;

    new_pcb->child_lock = malloc(sizeof(struct lock));
    if (new_pcb->child_lock == NULL) {
      free(new_pcb);
      t->pcb = NULL;
      success = false;
    }

    if (success) {
      // Initialize the child lock
      lock_init(new_pcb->child_lock);
    }
    list_init(&new_pcb->children);

    // Continue initializing the PCB as normal
    t->pcb->main_thread = t;
    strlcpy(t->pcb->process_name, t->name, sizeof t->name);
  }

  /* Initialize interrupt frame and load executable. */
  if (success) {
    memset(&if_, 0, sizeof if_);
    if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
    if_.cs = SEL_UCSEG;
    if_.eflags = FLAG_IF | FLAG_MBS;
    success = load(file_name, &if_.eip, &if_.esp, args);
  }

  /* Handle failure with succesful PCB malloc. Must free the PCB */
  if (!success && pcb_success) {
    // Avoid race where PCB is freed before t->pcb is set to NULL
    // If this happens, then an unfortuantely timed timer interrupt
    // can try to activate the pagedir, but it is now freed memory
    struct process* pcb_to_free = t->pcb;
    t->pcb = NULL;
    free(pcb_to_free);
  }

  /* Clean up. Exit on failure or jump to userspace */
  // palloc_free_page(file_name);
  if (!success) {
    // sema_up(&temporary);
    thread_exit();
  }

  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
  // asm volatile("movl %0, %%esp; jmp intr_exit" : : "g"(&if_) : "memory");
  do_iret(&if_);
  NOT_REACHED();
}

/* Waits for process with PID child_pid to die and returns its exit status.
   If it was terminated by the kernel (i.e. killed due to an
   exception), returns -1.  If child_pid is invalid or if it was not a
   child of the calling process, or if process_wait() has already
   been successfully called for the given PID, returns -1
   immediately, without waiting.

   This function will be implemented in problem 2-2.  For now, it
   does nothing. */
int process_wait(pid_t child_pid) { // procrss_wait(process_execute(task))
  // sema_down(&temporary);
  // direct child
  // struct list_elem* e;
  // struct child_process* child;

  struct thread* t = thread_current();
  struct thread* child = get_thread_by_tid(child_pid);
  if (child == NULL) {
    // Invalid child process or not a child of the current thread
    return -1;
  }

  sema_down(&child->join_sema);
  child->is_joined = true;



  // child = get_child_process(child_pid, t);
  // if (child == NULL) {
  //   return -1;
  // }
  // wait for child to exit
  // sema_down(&child->wait_sema);
  // remove child from list
  // sema_down(&thread_current()->child_lock);
  // list_remove(&child->elem);
  // sema_up(&thread_current()->child_lock);
  // get status
  // int status = child->status;
  // free(child);
  // sema_up(&temporary);
  return child->exit_status; // Return the exit status of the child process
}

/* 
fd alloc 
for pcb->fd_count
    pcb->fd_table[fd] = file
    current->fd = fd
*/
int setup_fd(struct file* file) {
  struct process* pcb = thread_current()->pcb;
  if (pcb->fd_count == 128) {
    return -1;
  }
  for (int i = 2; i < 128; i++) {
    if (pcb->fd_table[i] == NULL) {
      pcb->fd_table[i] = file;
      pcb->fd_count++;
      thread_current()->fd = i;
      return i;
    }
  }
  NOT_REACHED();
}

/* file* from fd */
struct file* get_file(int fd) {
  struct process* pcb = thread_current()->pcb;
  if (fd < 2 || fd >= 128) {
    return NULL;
  }
  if (pcb->fd_table[fd] == NULL) {
    return NULL;
  }
  return pcb->fd_table[fd];
}

static bool copy_page_table(uint32_t* pd, uint32_t* new_pd) {
  for (uint8_t* upage = 0; upage < (uint8_t*)PHYS_BASE; upage += PGSIZE) {
    void* kpage = pagedir_get_page(pd, upage);
    if (kpage != NULL) {
      // Copy the page to the new page directory
      void* new_kpage = palloc_get_page(PAL_USER);
      if (new_kpage == NULL) {
        return false;
      }
      memcpy(new_kpage, kpage, PGSIZE);
      pagedir_set_page(new_pd, upage, new_kpage, true);
    }
  }
  return true;
}

static void do_iret(void* if_) {
  struct intr_frame* if_copy = (struct intr_frame*)if_;
  asm volatile("movl %0, %%esp; jmp intr_exit" : : "g"(if_copy) : "memory");
  NOT_REACHED();
}

static void do_fork(void* parent) {
  struct fork_args* args = (struct fork_args*)parent;
  struct thread* parent_thread = args->parent;
  struct intr_frame* if_copy = args->if_copy;
  bool success;
  struct thread* t = thread_current();
  
  t->parent = parent_thread; // Set the parent thread
  /* Create pagedir */
  struct process* new_pcb = malloc(sizeof(struct process));
  success = new_pcb != NULL;
  if (success) {
    new_pcb->pagedir = pagedir_create();
    success = copy_page_table(parent_thread->pcb->pagedir, new_pcb->pagedir);
    t->pcb = new_pcb;
    t->pcb->main_thread = t;
    // Name the new thread
    strlcpy(new_pcb->process_name, parent_thread->pcb->process_name, sizeof parent_thread->pcb->process_name);
  }
  if (success) {
    new_pcb->fd_count = parent_thread->pcb->fd_count; 
    memset(new_pcb->fd_table, 0, sizeof(new_pcb->fd_table));
    // Copy the file descriptor table
    for (int i = 2; i < 128; i++) { // fd 0 and 1 are stdin and stdout
      if (parent_thread->pcb->fd_table[i] != NULL) {
        new_pcb->fd_table[i] = file_reopen(parent_thread->pcb->fd_table[i]);
        if (new_pcb->fd_table[i] == NULL) {
          success = false;
          break;
        }
        // Copy the file offset
        file_seek(new_pcb->fd_table[i], file_tell(parent_thread->pcb->fd_table[i]));
        new_pcb->fd_count++;
      }
    }
    new_pcb->fd_table[0] = parent_thread->pcb->fd_table[0]; // stdin
    new_pcb->fd_table[1] = parent_thread->pcb->fd_table[1]; // stdout 
  }
  if (success) {
    void* new_stack = palloc_get_page(PAL_USER);
    void* old_stack = parent_thread->stack;
    if (new_stack == NULL) {
      success = false;
    } else {
      t->stack = new_stack;
      memcpy(new_stack, old_stack, PGSIZE);
    }
  }
  if (!success) {
    // Free the new PCB and its page directory
    if (new_pcb != NULL) {
      if (new_pcb->pagedir != NULL) {
        pagedir_destroy(new_pcb->pagedir);
      }
      free(new_pcb);
    }
    // Signal the parent thread that the fork failed
    sema_up(args->sema);
    thread_exit();
  }
  lock_acquire(parent_thread->child_lock);
  list_push_back(&parent_thread->children, &t->child_elem);
  lock_release(parent_thread->child_lock);
  if_copy->eax = 0; // return 0 to child
  pagedir_activate(new_pcb->pagedir);
  sema_up(args->sema);
  do_iret(if_copy);
  NOT_REACHED();
}

pid_t process_fork(void) {
  struct thread* t = thread_current();
  t->is_fork = true;
  struct fork_args* args = malloc(sizeof(struct fork_args));
  // add child to list
  // struct child_process* child = malloc(sizeof(struct child_process));
  // if (child == NULL) {
  //   free(args);
  //   return -1;
  // }
  // memset(child, 0, sizeof(struct child_process));
  // sema_init(&child->wait_sema, 0);
  // child->status = -1; // -1 means not exited yet
  // child->is_fork = true;
  // // thread_current()->child_lock is initialized to 1
  // sema_down(&t->child_lock);
  // list_push_back(&t->children, &child->elem); // push to children list
  // sema_up(&t->child_lock);
  // sema_init(&child->wait_sema, 0);

  args->parent = t;
  args->sema = malloc(sizeof(struct semaphore));
  sema_init(args->sema, 0);
  args->if_copy = malloc(sizeof(struct intr_frame));
  memcpy(args->if_copy, &t->if_saved, sizeof(struct intr_frame));
  tid_t tid = thread_create(t->name, PRI_DEFAULT, do_fork, args); // child thread
  sema_down(args->sema);
  free(args->sema);
  free(args->if_copy);
  free(args);
  if (tid == TID_ERROR) {
    free(args);
    return -1;
  }
  // child->pid = tid;
  return tid;
}

/* Free the current process's resources. */
void process_exit(int status) {
  struct thread* cur = thread_current();
  // uint32_t* pd;

  // pid_t pid = cur->tid;
  // struct thread* t = thread_current()->parent;
  // struct child_process* child = get_child_process(pid, t);// actually itself

  // check all the children
  // waiting for all the children to exit
  if (cur->is_fork) {// wait for forked children to exit
    // sema_down(&cur->child_lock);
    // struct list_elem* e;
    // struct child_process* cur_child;
    // for (e = list_begin(&cur->children); e != list_end(&cur->children); e = list_next(e)) {
    //   cur_child = list_entry(e, struct child_process, elem);
    //   sema_up(&cur->child_lock);
    //   if (cur_child->is_fork) {
    //     sema_down(&cur_child->wait_sema);
    //     sema_down(&cur->child_lock);
    //     list_remove(&cur_child->elem);
    //     sema_up(&cur->child_lock);
    //   }
    //   sema_down(&cur->child_lock);
    // }
    // sema_up(&cur->child_lock);
    struct list_elem* e;
    struct thread* child_thread;
    lock_acquire(cur->child_lock);
    for (e = list_begin(&cur->children); e != list_end(&cur->children); e = list_next(e)) {
      child_thread = list_entry(e, struct thread, child_elem);
      lock_release(cur->child_lock);
      // Wait for the child thread to exit
      sema_down(&child_thread->join_sema);
      // Remove the child thread from the parent's children list
      lock_acquire(cur->child_lock);
      list_remove(&child_thread->child_elem);
    }
  }
  
  // itself
  // if (child != NULL) {
  //   // set status to status
  //   child->status = status;
  //   sema_up(&child->wait_sema);
  // }

  /* Set the exit status of the current thread */
  cur->exit_status = status;

  /* Close all open files. */
  int i = 0;
  while (cur->pcb->fd_count > 0 && i < 128) {
    /* Close the file descriptor */
    if (cur->pcb->fd_table[i] != NULL) {
      file_close(cur->pcb->fd_table[i]);
      cur->pcb->fd_table[i] = NULL;
      cur->pcb->fd_count--;
    }
    i++;
  }

  sema_up(&cur->join_sema);

  /* If this thread does not have a PCB, don't worry */
  if (cur->pcb == NULL) {
    thread_exit();
    NOT_REACHED();
  }

  // /* Destroy the current process's page directory and switch back
  //    to the kernel-only page directory. */
  // pd = cur->pcb->pagedir;
  // if (pd != NULL) {
  //   /* Correct ordering here is crucial.  We must set
  //        cur->pcb->pagedir to NULL before switching page directories,
  //        so that a timer interrupt can't switch back to the
  //        process page directory.  We must activate the base page
  //        directory before destroying the process's page
  //        directory, or our active page directory will be one
  //        that's been freed (and cleared). */
  //   cur->pcb->pagedir = NULL;
  //   pagedir_activate(NULL);
  //   pagedir_destroy(pd);
  // }

  /* Free the PCB of this process and kill this thread
     Avoid race where PCB is freed before t->pcb is set to NULL
     If this happens, then an unfortuantely timed timer interrupt
     can try to activate the pagedir, but it is now freed memory */
  // struct process* pcb_to_free = cur->pcb;
  // cur->pcb = NULL;
  // free(pcb_to_free);

  // sema_up(&temporary);
  thread_exit();
}

/* Sets up the CPU for running user code in the current
   thread. This function is called on every context switch. */
void process_activate(void) {
  struct thread* t = thread_current();

  /* Activate thread's page tables. */
  if (t->pcb != NULL && t->pcb->pagedir != NULL)
    pagedir_activate(t->pcb->pagedir);
  else
    pagedir_activate(NULL);

  /* Set thread's kernel stack for use in processing interrupts.
     This does nothing if this is not a user process. */
  tss_update();
}

/* We load ELF binaries.  The following definitions are taken
   from the ELF specification, [ELF1], more-or-less verbatim.  */

/* ELF types.  See [ELF1] 1-2. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

/* For use with ELF types in printf(). */
#define PE32Wx PRIx32 /* Print Elf32_Word in hexadecimal. */
#define PE32Ax PRIx32 /* Print Elf32_Addr in hexadecimal. */
#define PE32Ox PRIx32 /* Print Elf32_Off in hexadecimal. */
#define PE32Hx PRIx16 /* Print Elf32_Half in hexadecimal. */

/* Executable header.  See [ELF1] 1-4 to 1-8.
   This appears at the very beginning of an ELF binary. */
struct Elf32_Ehdr {
  unsigned char e_ident[16];
  Elf32_Half e_type;
  Elf32_Half e_machine;
  Elf32_Word e_version;
  Elf32_Addr e_entry;
  Elf32_Off e_phoff;
  Elf32_Off e_shoff;
  Elf32_Word e_flags;
  Elf32_Half e_ehsize;
  Elf32_Half e_phentsize;
  Elf32_Half e_phnum;
  Elf32_Half e_shentsize;
  Elf32_Half e_shnum;
  Elf32_Half e_shstrndx;
};

/* Program header.  See [ELF1] 2-2 to 2-4.
   There are e_phnum of these, starting at file offset e_phoff
   (see [ELF1] 1-6). */
struct Elf32_Phdr {
  Elf32_Word p_type;
  Elf32_Off p_offset;
  Elf32_Addr p_vaddr;
  Elf32_Addr p_paddr;
  Elf32_Word p_filesz;
  Elf32_Word p_memsz;
  Elf32_Word p_flags;
  Elf32_Word p_align;
};

/* Values for p_type.  See [ELF1] 2-3. */
#define PT_NULL 0           /* Ignore. */
#define PT_LOAD 1           /* Loadable segment. */
#define PT_DYNAMIC 2        /* Dynamic linking info. */
#define PT_INTERP 3         /* Name of dynamic loader. */
#define PT_NOTE 4           /* Auxiliary info. */
#define PT_SHLIB 5          /* Reserved. */
#define PT_PHDR 6           /* Program header table. */
#define PT_STACK 0x6474e551 /* Stack segment. */

/* Flags for p_flags.  See [ELF3] 2-3 and 2-4. */
#define PF_X 1 /* Executable. */
#define PF_W 2 /* Writable. */
#define PF_R 4 /* Readable. */

static bool setup_stack(void** esp, struct thread_args* args);
static bool validate_segment(const struct Elf32_Phdr*, struct file*);
static bool load_segment(struct file* file, off_t ofs, uint8_t* upage, uint32_t read_bytes,
                         uint32_t zero_bytes, bool writable);

/* Loads an ELF executable from FILE_NAME into the current thread.
   Stores the executable's entry point into *EIP
   and its initial stack pointer into *ESP.
   Returns true if successful, false otherwise. */
bool load(const char* file_name, void (**eip)(void), void** esp, struct thread_args* args) {
  struct thread* t = thread_current();
  struct Elf32_Ehdr ehdr;
  struct file* file = NULL;
  off_t file_ofs;
  bool success = false;
  int i;

  /* Allocate and activate page directory. */
  t->pcb->pagedir = pagedir_create();
  if (t->pcb->pagedir == NULL)
    goto done;
  process_activate();

  /* Open executable file. */
  file = filesys_open(file_name, true);
  if (file == NULL) {
    printf("load: %s: open failed\n", file_name);
    goto done;
  }
  

  /* Read and verify executable header. */
  if (file_read(file, &ehdr, sizeof ehdr) != sizeof ehdr ||
      memcmp(ehdr.e_ident, "\177ELF\1\1\1", 7) || ehdr.e_type != 2 || ehdr.e_machine != 3 ||
      ehdr.e_version != 1 || ehdr.e_phentsize != sizeof(struct Elf32_Phdr) || ehdr.e_phnum > 1024) {
    printf("load: %s: error loading executable\n", file_name);
    goto done;
  }

  /* Read program headers. */
  file_ofs = ehdr.e_phoff;
  for (i = 0; i < ehdr.e_phnum; i++) {
    struct Elf32_Phdr phdr;

    if (file_ofs < 0 || file_ofs > file_length(file))
      goto done;
    file_seek(file, file_ofs);

    if (file_read(file, &phdr, sizeof phdr) != sizeof phdr)
      goto done;
    file_ofs += sizeof phdr;
    switch (phdr.p_type) {
      case PT_NULL:
      case PT_NOTE:
      case PT_PHDR:
      case PT_STACK:
      default:
        /* Ignore this segment. */
        break;
      case PT_DYNAMIC:
      case PT_INTERP:
      case PT_SHLIB:
        goto done;
      case PT_LOAD:
        if (validate_segment(&phdr, file)) {
          bool writable = (phdr.p_flags & PF_W) != 0;
          uint32_t file_page = phdr.p_offset & ~PGMASK;
          uint32_t mem_page = phdr.p_vaddr & ~PGMASK;
          uint32_t page_offset = phdr.p_vaddr & PGMASK;
          uint32_t read_bytes, zero_bytes;
          if (phdr.p_filesz > 0) {
            /* Normal segment.
                     Read initial part from disk and zero the rest. */
            read_bytes = page_offset + phdr.p_filesz;
            zero_bytes = (ROUND_UP(page_offset + phdr.p_memsz, PGSIZE) - read_bytes);
          } else {
            /* Entirely zero.
                     Don't read anything from disk. */
            read_bytes = 0;
            zero_bytes = ROUND_UP(page_offset + phdr.p_memsz, PGSIZE);
          }
          if (!load_segment(file, file_page, (void*)mem_page, read_bytes, zero_bytes, writable))
            goto done;
        } else
          goto done;
        break;
    }
  }

  /* Set up stack. */
  if (!setup_stack(esp, args))
    goto done;

  /* Start address. */
  *eip = (void (*)(void))ehdr.e_entry;

  success = true;

done:
  /* We arrive here whether the load is successful or not. */
  file_close(file);
  return success;
}

/* load() helpers. */

static bool install_page(void* upage, void* kpage, bool writable);

/* Checks whether PHDR describes a valid, loadable segment in
   FILE and returns true if so, false otherwise. */
static bool validate_segment(const struct Elf32_Phdr* phdr, struct file* file) {
  /* p_offset and p_vaddr must have the same page offset. */
  if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK))
    return false;

  /* p_offset must point within FILE. */
  if (phdr->p_offset > (Elf32_Off)file_length(file))
    return false;

  /* p_memsz must be at least as big as p_filesz. */
  if (phdr->p_memsz < phdr->p_filesz)
    return false;

  /* The segment must not be empty. */
  if (phdr->p_memsz == 0)
    return false;

  /* The virtual memory region must both start and end within the
     user address space range. */
  if (!is_user_vaddr((void*)phdr->p_vaddr))
    return false;
  if (!is_user_vaddr((void*)(phdr->p_vaddr + phdr->p_memsz)))
    return false;

  /* The region cannot "wrap around" across the kernel virtual
     address space. */
  if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
    return false;

  /* Disallow mapping page 0.
     Not only is it a bad idea to map page 0, but if we allowed
     it then user code that passed a null pointer to system calls
     could quite likely panic the kernel by way of null pointer
     assertions in memcpy(), etc. */
  if (phdr->p_vaddr < PGSIZE)
    return false;

  /* It's okay. */
  return true;
}

/* Loads a segment starting at offset OFS in FILE at address
   UPAGE.  In total, READ_BYTES + ZERO_BYTES bytes of virtual
   memory are initialized, as follows:

        - READ_BYTES bytes at UPAGE must be read from FILE
          starting at offset OFS.

        - ZERO_BYTES bytes at UPAGE + READ_BYTES must be zeroed.

   The pages initialized by this function must be writable by the
   user process if WRITABLE is true, read-only otherwise.

   Return true if successful, false if a memory allocation error
   or disk read error occurs. */
static bool load_segment(struct file* file, off_t ofs, uint8_t* upage, uint32_t read_bytes,
                         uint32_t zero_bytes, bool writable) {
  ASSERT((read_bytes + zero_bytes) % PGSIZE == 0);
  ASSERT(pg_ofs(upage) == 0);
  ASSERT(ofs % PGSIZE == 0);

  file_seek(file, ofs);
  while (read_bytes > 0 || zero_bytes > 0) {
    /* Calculate how to fill this page.
         We will read PAGE_READ_BYTES bytes from FILE
         and zero the final PAGE_ZERO_BYTES bytes. */
    size_t page_read_bytes = read_bytes < PGSIZE ? read_bytes : PGSIZE;
    size_t page_zero_bytes = PGSIZE - page_read_bytes;

    /* Get a page of memory. */
    uint8_t* kpage = palloc_get_page(PAL_USER);
    if (kpage == NULL)
      return false;

    /* Load this page. */
    if (file_read(file, kpage, page_read_bytes) != (int)page_read_bytes) {
      palloc_free_page(kpage);
      return false;
    }
    memset(kpage + page_read_bytes, 0, page_zero_bytes);

    /* Add the page to the process's address space. */
    if (!install_page(upage, kpage, writable)) {
      palloc_free_page(kpage);
      return false;
    }

    /* Advance. */
    read_bytes -= page_read_bytes;
    zero_bytes -= page_zero_bytes;
    upage += PGSIZE;
  }
  return true;
}

/* Create a minimal stack by mapping a zeroed page at the top of
   user virtual memory. 
                             +----------------+
                  0xbffffe7c |        3       |
                  0xbffffe78 |        2       |
                  0xbffffe74 |        1       |
stack pointer --> 0xbffffe70 | return address |
                             +----------------+
   */

/*
  Stack acutally looks like this:
  +----------------+
  |     argv[0]    | <- argv[0] = 0xbffffe7c
  |     argv[1]    | <- argv[1] = 0xbffffe78
  |     argv[2]    | <- argv[2] = 0xbffffe74
  |     argv[3]    | <- argv[3] = 0xbffffe70
  |       ...      |
  |   argv[n - 1]  | <- argv[n] = 0xbffffe70 - 4 * n
  |      null      | <- argv[n + 1] = 0xbffffe70 - 4 * (n + 1)
  |      argv      | <- argv = 0xbffffe70 - 4 * (n + 2) (pointer to argv)
  |      argc      | <- argc = 0xbffffe70 - 4 * (n + 3)
  | return address |
  +----------------+
*/
static bool setup_stack(void** esp, struct thread_args* args) {
  uint8_t* kpage;
  bool success = false;
  char* argv_addr[args->argc];
  int i;

  kpage = palloc_get_page(PAL_USER | PAL_ZERO);
  if (kpage != NULL) {
    success = install_page(((uint8_t*)PHYS_BASE) - PGSIZE, kpage, true);
    if (success)
      *esp = PHYS_BASE;
    else
      palloc_free_page(kpage);
  }

  if (!success)
    return false;

  /* Store the argv strings to the stack */
  for (i = args->argc - 1; i >= 0; i--) {
    int len = strlen(args->argv[i]) + 1;
    // align
    if ((int)((uintptr_t)*esp & 0xf) - len < 0) {
      *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0);
    }
    *esp -= len;
    argv_addr[i] = *esp;
    memcpy(*esp, args->argv[i], strlen(args->argv[i]) + 1);
  }

  // if ((int)((uintptr_t)*esp & 0xf) - sizeof(char*) < 0) {
    *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0);
  // }

  /* Store the argv addresses to the stack */
  *esp -= sizeof(char*); // 4 bit
  *(char**)*esp = NULL; // argv[argc] = NULL

  /* Word align the stack pointer */
  *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0);

  *esp -= sizeof(char*) * (4 - (args->argc + 2) % 4); // 4 bit, align for below

  for (i = args->argc - 1; i >= 0; i--) {
    *esp -= sizeof(char*); // 4 bit
    *(char**)*esp = argv_addr[i];
  }

  // *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0);

  /* Store argv */
  char** argv = *esp;
  *esp -= sizeof(char**); // 4 bit
  *(char***)*esp = argv;

  /* Store argc */
  *esp -= sizeof(int); // 4 bit
  *(int*)*esp = args->argc;

  /* Store return address */
  *esp -= sizeof(void*); // 4 bit
  *(void**)*esp = NULL;
  
  // *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0);

  return success;
}

/* Adds a mapping from user virtual address UPAGE to kernel
   virtual address KPAGE to the page table.
   If WRITABLE is true, the user process may modify the page;
   otherwise, it is read-only.
   UPAGE must not already be mapped.
   KPAGE should probably be a page obtained from the user pool
   with palloc_get_page().
   Returns true on success, false if UPAGE is already mapped or
   if memory allocation fails. */
static bool install_page(void* upage, void* kpage, bool writable) {
  struct thread* t = thread_current();

  /* Verify that there's not already a page at that virtual
     address, then map our page there. */
  return (pagedir_get_page(t->pcb->pagedir, upage) == NULL &&
          pagedir_set_page(t->pcb->pagedir, upage, kpage, writable));
}

/* Returns true if t is the main thread of the process p */
bool is_main_thread(struct thread* t, struct process* p) { return p->main_thread == t; }

/* Gets the PID of a process */
pid_t get_pid(struct process* p) { return (pid_t)p->main_thread->tid; }

/* Creates a new stack for the thread and sets up its arguments.
   Stores the thread's entry point into *EIP and its initial stack
   pointer into *ESP. Handles all cleanup if unsuccessful. Returns
   true if successful, false otherwise.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. You may find it necessary to change the
   function signature. */
static bool setup_thread(void (**eip)(void), void** esp, struct pthread_args* args) {
  stub_fun sf = *args->stub; // thread start function
  pthread_fun tf = *args->fun; // thread function 
  uint8_t* kpage;
  bool success = false;

  /* Allocate a page of memory for the user stack. */
  kpage = palloc_get_page(PAL_USER | PAL_ZERO);
  if (kpage != NULL) {
    /* Install the page at the top of the user stack. */
    success = install_page(((uint8_t*)PHYS_BASE) - PGSIZE, kpage, true);
    if (success) {
      *esp = PHYS_BASE; // Set the initial stack pointer

      /* Initialize the stack with the thread function and its arguments. */
      *esp -= sizeof(pthread_fun); // Reserve space for the thread function
      memcpy(*esp, &tf, sizeof(pthread_fun)); // Copy the thread function to the stack

      *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0); // Align the stack pointer

      *esp -= sizeof(void*); // Reserve space for the argument
      memcpy(*esp, &args->arg, sizeof(void*)); // Copy the argument to the stack

      *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0); // Align the stack pointer again

      *esp -= sizeof(void*); // Reserve space for the return address
      *(void**)*esp = NULL; // Set the return address to NULL

      *eip = (void (*)(void))sf; // Set the entry point to the thread start function
    } else {
      palloc_free_page(kpage);
    }
  }
  if (!success) {
    return false; // Failed to set up the thread
  }
  return true; // Successfully set up the thread
}

/* Starts a new thread with a new user stack running SF, which takes
   TF and ARG as arguments on its user stack. This new thread may be
   scheduled (and may even exit) before pthread_execute () returns.
   Returns the new thread's TID or TID_ERROR if the thread cannot
   be created properly.

   This function will be implemented in Project 2: Multithreading and
   should be similar to process_execute (). For now, it does nothing.
   */
tid_t pthread_execute(stub_fun sf, pthread_fun tf, void* arg) {
  struct pthread_args* args = malloc(sizeof(struct pthread_args));
  if (args == NULL) {
    free(args);
    return TID_ERROR; // Failed to allocate memory for PCB or args
  }
  struct thread* t = thread_current();
  args->magic = MAGIC; 
  args->fun = &tf;
  args->stub = &sf;
  args->arg = arg;
  args->pcb = t->pcb; // current process control block


  return thread_create("pthread", PRI_DEFAULT, start_pthread, args);
}

/* A thread function that creates a new user thread and starts it
   running. Responsible for adding itself to the list of threads in
   the PCB.

   This function will be implemented in Project 2: Multithreading and
   should be similar to start_process (). For now, it does nothing. */
static void start_pthread(void* exec_) {
  struct pthread_args* args = (struct pthread_args*)exec_;
  struct thread* t = thread_current(); // new thread
  struct intr_frame if_;

  ASSERT(args->magic == MAGIC); // check magic number

  t->pcb = args->pcb; // set the PCB of the new thread
  lock_acquire(t->pcb->child_lock); // lock the PCB to add the thread
  list_push_back(&t->pcb->children, &t->pthread_elem); // add to the list of threads in the PCB
  lock_release(t->pcb->child_lock); // release the PCB lock
  
  process_activate(); // activate the process's page directory

  sema_init(&t->join_sema, 0); // initialize the join semaphore
  /* Initialize interrupt frame. */
  memset(&if_, 0, sizeof if_);
  if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
  if_.cs = SEL_UCSEG;
  if_.eflags = FLAG_IF | FLAG_MBS;
  if (setup_thread(&if_.eip, &if_.esp, args)) {
    free(args);
    thread_exit();
  }

  // asm volatile("movl %0, %%esp; jmp intr_exit" : : "g"(&if_) : "memory");
  do_iret(&if_); // Switch to user mode and start the thread
  NOT_REACHED();
}

/* Waits for thread with TID to die, if that thread was spawned
   in the same process and has not been waited on yet. Returns TID on
   success and returns TID_ERROR on failure immediately, without
   waiting.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. */
tid_t pthread_join(tid_t tid) { 
  // run in user mode
  struct thread* t = get_thread_by_tid(tid);
  if (t->is_joined) {
    return TID_ERROR; // already joined
  }
  if (t == NULL || t->pcb == NULL || t->pcb->main_thread != thread_current()) {
    return TID_ERROR; // not a valid thread or not in the same process
  }
  // wait for the thread to exit
  sema_down(&t->join_sema);
  t->is_joined = true; // mark the thread as joined
  return tid; 
}

/* Free the current thread's resources. Most resources will
   be freed on thread_exit(), so all we have to do is deallocate the
   thread's userspace stack. Wake any waiters on this thread.

   The main thread should not use this function. See
   pthread_exit_main() below.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. */
void pthread_exit(void) {
  struct thread* t = thread_current();
  struct process* pcb = t->pcb;

  /* If this is the main thread, we should not exit. */
  if (pcb == NULL || pcb->main_thread != t) {
    sema_up(&t->join_sema); // wake up any waiters
    thread_exit();
    NOT_REACHED();
  }

  pthread_exit_main();
}

/* Only to be used when the main thread explicitly calls pthread_exit.
   The main thread should wait on all threads in the process to
   terminate properly, before exiting itself. When it exits itself, it
   must terminate the process in addition to all necessary duties in
   pthread_exit.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. */
void pthread_exit_main(void) {
  struct process* pcb = thread_current()->pcb;

  lock_acquire(pcb->child_lock); // lock the PCB to remove the main thread
  while (!list_empty(&pcb->children)) {
    struct list_elem* e = list_pop_front(&pcb->children);
    struct thread* t = list_entry(e, struct thread, pthread_elem);
    if (t->is_joined) continue; // already joined
    lock_release(pcb->child_lock); // release the PCB lock
    pthread_join(t->tid); // wait for the thread to exit
    lock_acquire(pcb->child_lock); // lock the PCB to remove the thread
  }
  lock_release(pcb->child_lock); // release the PCB lock
  sema_up(&thread_current()->join_sema); // wake up any waiters
  process_exit(0); // exit the process
  free(pcb->pagedir); // free the page directory
  pcb->pagedir = NULL; // set the page directory to NULL
  free(pcb); // free the PCB


  NOT_REACHED();
}
