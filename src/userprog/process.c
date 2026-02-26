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
#include "filesys/cache.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"

#ifdef VM
#include "vm/page.h"
#include "vm/frame.h"
#include "vm/swap.h"
#endif

#define MAGIC 0x464c457f
#define MAX_PROCESS_SIZE 64
// static struct semaphore temporary;
static thread_func start_process NO_RETURN;
static thread_func start_pthread NO_RETURN;
struct thread_args {
  unsigned magic;
  char* argv[128];
  int argc;
  struct child_info* child_info;
};

struct fork_args {
  struct thread* parent;
  struct semaphore* sema;
  struct intr_frame* if_copy;
  struct child_info* child_info;
};

struct pthread_args {
  unsigned magic;
  pthread_fun fun;
  stub_fun stub;
  void* arg;
  struct process* pcb; // PCB of the thread
  struct child_info* child_info;
};

static bool load(const char* file_name, void (**eip)(void), void** esp, struct thread_args* args);
static bool setup_thread(void (**eip)(void), void** esp, struct pthread_args* args);
static void do_iret(void* if_);
static bool install_page(void* upage, void* kpage, bool writable);
static bool pcb_cleanup(struct process* pcb);
static void thread_cleanup_stack(struct thread* t);

#ifdef VM
static struct supplemental_page_entry* allocate_stack_page(void);
#else
static void* allocate_stack_page(void);
#endif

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
  
  if (success) {
    /* Initialize child_infos list and lock for main thread */
    list_init(&t->pcb->child_infos);
    lock_init(&t->pcb->child_lock);
    /* No executable open for the initial main thread */
    t->pcb->exe_file = NULL;
    
    /* Initialize user locks table */
    lock_init(&t->pcb->lock_table_lock);
    for (int i = 0; i < 64; i++) {
      t->pcb->lock_used[i] = false;
    }

    /* Initialize user semaphore table */
    lock_init(&t->pcb->sema_table_lock);
    for (int i = 0; i < 64; i++) {
      t->pcb->sema_used[i] = false;
    }
  }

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
  struct thread* cur = thread_current();

  /* Make a copy of FILE_NAME.
     Otherwise there's a race between the caller and load(). */
  fn_copy = palloc_get_page(0);
  if (fn_copy == NULL)
    return TID_ERROR;
  strlcpy(fn_copy, file_name, PGSIZE);

  /* Create a child_info struct for the new process. */
  struct child_info* child_info = malloc(sizeof(struct child_info));
  if (child_info == NULL) {
    palloc_free_page(fn_copy);
    return TID_ERROR;
  }
  child_info->tid = TID_ERROR; // Will be set later
  child_info->parent_tid = cur->tid;
  child_info->is_process = true;
  child_info->waited = false;
  child_info->join_waited = false;
  sema_init(&child_info->wait_sema, 0);
  sema_init(&child_info->join_sema, 0);
  sema_init(&child_info->load_sema, 0);
  lock_init(&child_info->join_lock);

  struct thread_args* args = malloc(sizeof(struct thread_args));
  if (args == NULL) {
    palloc_free_page(fn_copy);
    free(child_info);
    return TID_ERROR;
  }
  args->magic = MAGIC;
  args->argc = 0;
  args->child_info = child_info;
  char* token;
  char* save_ptr;

  char* fn_copy_for_strtok = fn_copy;
  while ((token = strtok_r(fn_copy_for_strtok, " ", &save_ptr)) != NULL) {
    args->argv[args->argc] = malloc(strlen(token) + 1);
    if (args->argv[args->argc] == NULL) {
        // Handle allocation failure
        for (int i = 0; i < args->argc; i++) {
            free(args->argv[i]);
        }
        free(args);
        free(child_info);
        palloc_free_page(fn_copy);
        return TID_ERROR;
    }
    strlcpy(args->argv[args->argc], token, strlen(token) + 1);
    args->argc++;
    fn_copy_for_strtok = NULL;
  }
  
  /* Create a new thread to execute FILE_NAME. */
  tid = thread_create(args->argv[0], PRI_DEFAULT, start_process, args);

  if (tid == TID_ERROR) {
    palloc_free_page(fn_copy);
    for (int i = 0; i < args->argc; i++) {
        free(args->argv[i]);
    }
    free(args);
    free(child_info);
    return TID_ERROR;
  }

  /* Wait for the child process to load. */
  sema_down(&child_info->load_sema);

  if (!child_info->load_success) {
    // The child failed to load, so we should clean up.
    // The child_info will be cleaned up by the parent in process_wait or process_exit.
    return TID_ERROR;
  }

  /* Set child's TID and link it to its info block. */
  child_info->tid = tid;
  struct thread* child_thread = get_thread_by_tid(tid);

  /* Add child to parent's list. */
  lock_acquire(&cur->pcb->child_lock);
  list_push_back(&cur->pcb->child_infos, &child_info->elem);
  lock_release(&cur->pcb->child_lock);

  palloc_free_page(fn_copy);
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
  t->self_child_info = args->child_info;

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

    if (success) {
      // Initialize the child lock and list
      lock_init(&new_pcb->child_lock);
      lock_init(&new_pcb->fd_lock);
      list_init(&new_pcb->child_infos);
      
      /* Initialize user locks table */
      lock_init(&new_pcb->lock_table_lock);
      for (int i = 0; i < 64; i++) {
        new_pcb->lock_used[i] = false;
      }

      /* Initialize user semaphore table */
      lock_init(&new_pcb->sema_table_lock);
      for (int i = 0; i < 64; i++) {
        new_pcb->sema_used[i] = false;
      }
    }

    // Continue initializing the PCB as normal
    t->pcb->main_thread = t;
    strlcpy(t->pcb->process_name, t->name, sizeof t->name);
    t->pcb->exe_file = NULL;
    t->pcb->ref_count = 1;

    #ifdef VM
      /* Initialize supplemental page table */
      if (success) {
        spt_init(&new_pcb->spt);
        lock_init(&new_pcb->mmap_lock);
        for (int i = 0; i < MAX_MMAPS; i++) {
          new_pcb->mmap_list[i] = NULL;
        }
      }
    #endif

    /* Set current working directory to parent's cwd */
    struct thread* parent = args->child_info != NULL ? get_thread_by_tid(args->child_info->parent_tid) : NULL;
    if (parent != NULL && parent->pcb != NULL && parent->pcb->cwd != NULL) {
      new_pcb->cwd = dir_reopen(parent->pcb->cwd);
    } else {
      new_pcb->cwd = dir_open_root();
    }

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
    #ifdef VM
    spt_destroy(&t->pcb->spt);
    #endif
    if (new_pcb->cwd != NULL) {
      dir_close(new_pcb->cwd);
    }
    struct process* pcb_to_free = t->pcb;
    t->pcb = NULL;
    free(pcb_to_free);
    
  }

  /* Clean up. Exit on failure or jump to userspace */
  // palloc_free_page(file_name);
  args->child_info->load_success = success;
  sema_up(&args->child_info->load_sema);
  if (!success) {
    thread_exit();
  }

  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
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
int process_wait(pid_t child_pid) {
  struct thread* cur = thread_current();
  struct child_info* child_info = NULL;
  struct list_elem* e;

  if (cur->pcb == NULL) {
    return -1;
  }

  lock_acquire(&cur->pcb->child_lock);

  /* Find the child in the parent's list of children. */
  for (e = list_begin(&cur->pcb->child_infos); e != list_end(&cur->pcb->child_infos); e = list_next(e)) {
    struct child_info* ci = list_entry(e, struct child_info, elem);
    if (ci->tid == child_pid) {
      child_info = ci;
      break;
    }
  }

  if (child_info == NULL || !child_info->is_process) {
    /* Child not found or is not a process. */
    lock_release(&cur->pcb->child_lock);
    return -1;
  }

  if (child_info->waited) {
    /* Already waited on this child. */
    lock_release(&cur->pcb->child_lock);
    return -1;
  }
  
  child_info->waited = true;
  lock_release(&cur->pcb->child_lock);

  /* Wait for the child to exit. The child will signal wait_sema on exit. */
  sema_down(&child_info->wait_sema);

  lock_acquire(&cur->pcb->child_lock);
  int exit_status = child_info->exit_status;

  lock_release(&cur->pcb->child_lock);

  return exit_status;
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

static void do_fork(void* f_args) {
  struct fork_args* args = (struct fork_args*)f_args;
  struct thread* parent_thread = args->parent;
  struct intr_frame if_local;
  memcpy(&if_local, args->if_copy, sizeof(struct intr_frame));
  free(args->if_copy);
  args->if_copy = NULL;
  struct child_info* child_info = args->child_info;
  bool success;
  struct thread* t = thread_current();
  
  t->self_child_info = child_info; // Link child thread to its info block

  /* Create pagedir */
  struct process* new_pcb = malloc(sizeof(struct process));
  success = new_pcb != NULL;
  if (success) {
    new_pcb->pagedir = pagedir_create();
    #ifdef VM
    spt_init(&new_pcb->spt);
    #endif
    if (new_pcb->pagedir == NULL) {
        success = false;
    } else {
      #ifdef VM
      success = spt_clone(&new_pcb->spt, &parent_thread->pcb->spt, new_pcb);
      #else
      success = copy_page_table(parent_thread->pcb->pagedir, new_pcb->pagedir);
      #endif
    }
    t->pcb = new_pcb;
    t->pcb->main_thread = t;
    strlcpy(new_pcb->process_name, parent_thread->pcb->process_name, sizeof parent_thread->pcb->process_name);
  }
  if (success) {
    new_pcb->fd_count = parent_thread->pcb->fd_count;
    // Copy the file descriptor table, including stdin and stdout
    for (int i = 0; i < 128; i++) {
      if (parent_thread->pcb->fd_table[i] != NULL) {
        if (i < 2) { // For stdin and stdout, just copy the pointer
          new_pcb->fd_table[i] = parent_thread->pcb->fd_table[i];
        } else { // For other files, reopen to share the underlying file object
          new_pcb->fd_table[i] = duplicate_file(parent_thread->pcb->fd_table[i]);
          if (new_pcb->fd_table[i] == NULL) {
            // Clean up previously reopened files
            for (int j = 2; j < i; j++) {
              file_close(new_pcb->fd_table[j]);
            }
            success = false;
            break;
          }
        }
      } else {
        new_pcb->fd_table[i] = NULL;
      }
    }
    if (!success) {
        // if file_reopen failed, we need to free the pcb and pagedir
        pagedir_destroy(new_pcb->pagedir);
        #ifdef VM
        spt_destroy(&new_pcb->spt);
        #endif
        free(new_pcb);
        t->pcb = NULL;
        child_info->tid = TID_ERROR;
        child_info->upage = NULL;
        sema_up(args->sema);
        thread_exit();
    }

    if (success) {
      new_pcb->exe_file = file_reopen(parent_thread->pcb->exe_file);
      new_pcb->ref_count = 1;
    }

    /* Initialize child_infos list and lock */
    list_init(&new_pcb->child_infos);
    lock_init(&new_pcb->child_lock);
    lock_init(&new_pcb->fd_lock);
    
    /* Initialize user locks table */
    lock_init(&new_pcb->lock_table_lock);
    for (int i = 0; i < 64; i++) {
      new_pcb->lock_used[i] = false;
    }

    /* Initialize user semaphore table */
    lock_init(&new_pcb->sema_table_lock);
    for (int i = 0; i < 64; i++) {
      new_pcb->sema_used[i] = false;
    }

    #ifdef VM
    /* Initialize supplemental page table */
    lock_init(&new_pcb->mmap_lock);
    for (int i = 0; i < MAX_MMAPS; i++) {
      if (parent_thread->pcb->mmap_list[i] != NULL) {
        // Duplicate mmap entries
        mmap_duplicate(parent_thread->pcb->mmap_list[i], new_pcb);
        if (new_pcb->mmap_list[i] == NULL) {
          success = false;
          break;
        }
      } else {
        new_pcb->mmap_list[i] = NULL;
      }
    }
    #endif
  }

  if (!success) {
    printf("Fork failed in do_fork with parent PID: %d\n", parent_thread->tid);
    if (new_pcb != NULL) {
      #ifdef VM
      spt_destroy(&new_pcb->spt);
      for (int i = 0; i < MAX_MMAPS; i++) {
        if (new_pcb->mmap_list[i] != NULL) {
          munmap(i, new_pcb);
        }
      }
      #endif
      if (new_pcb->pagedir != NULL) {
        pagedir_destroy(new_pcb->pagedir);
      }
      free(new_pcb);
      t->pcb = NULL;
    }
    child_info->tid = TID_ERROR; // Mark as failed
    sema_up(args->sema);
    thread_exit();
  }

  /* Set current working directory to parent's cwd */
  if (parent_thread->pcb != NULL && parent_thread->pcb->cwd != NULL) {
    new_pcb->cwd = dir_reopen(parent_thread->pcb->cwd);
  } else {
    new_pcb->cwd = dir_open_root();
  }

  if_local.eax = 0; // return 0 to child
  pagedir_activate(new_pcb->pagedir);
  sema_up(args->sema);
  do_iret(&if_local);
  NOT_REACHED();
}

pid_t process_fork(void) {
  struct thread* t = thread_current();
  struct fork_args* args = malloc(sizeof(struct fork_args));
  if (args == NULL) {
    return TID_ERROR;
  }

  struct child_info* child_info = malloc(sizeof(struct child_info));
  if (child_info == NULL) {
    free(args);
    return TID_ERROR;
  }
  child_info->tid = TID_ERROR;
  child_info->parent_tid = t->tid;
  child_info->is_process = true;
  child_info->waited = false;
  child_info->join_waited = false;
  sema_init(&child_info->wait_sema, 0);
  sema_init(&child_info->join_sema, 0);
  lock_init(&child_info->join_lock);

  args->parent = t;
  args->sema = malloc(sizeof(struct semaphore));
  if (args->sema == NULL) {
    free(child_info);
    free(args);
    return TID_ERROR;
  }
  sema_init(args->sema, 0);

  args->if_copy = malloc(sizeof(struct intr_frame));
  if (args->if_copy == NULL) {
    free(args->sema);
    free(child_info);
    free(args);
    return TID_ERROR;
  }
  memcpy(args->if_copy, &t->if_saved, sizeof(struct intr_frame));
  
  args->child_info = child_info;

  tid_t tid = thread_create(t->name, PRI_DEFAULT, do_fork, args);

  if (tid == TID_ERROR) {
    free(args->if_copy);
    free(args->sema);
    free(child_info);
    free(args);
    return TID_ERROR;
  }

  child_info->tid = tid;
  child_info->is_forked_child = true;
  lock_acquire(&t->pcb->child_lock);
  list_push_back(&t->pcb->child_infos, &child_info->elem);
  lock_release(&t->pcb->child_lock);

  sema_down(args->sema); // Wait for child to be ready or fail

  if (child_info->tid == TID_ERROR) { // Check if fork failed
    tid = TID_ERROR;
  }

  free(args->sema);
  free(args);
  
  return tid;
}

/* Free the current process's resources. */
void process_exit(int status) {
  struct thread* cur = thread_current();
  cur->exit_status = status; // Store status for parent
  if (cur->pcb != NULL && cur->pcb->main_thread == cur) {
    printf("%s: exit(%d)\n", cur->pcb->process_name, status);
  }

  /* Implicitly wait for any forked children that haven't been waited on. */
  if (cur->pcb != NULL) {
    struct list* child_list = &cur->pcb->child_infos;
    struct list_elem* e = list_begin(child_list);
    while (e != list_end(child_list)) {
      struct child_info* ci = list_entry(e, struct child_info, elem);
      struct list_elem* next = list_next(e);
      if (ci->is_forked_child && !ci->waited) {
        process_wait(ci->tid);
      }
      e = next;
    }
  }

  /* Use the self_child_info pointer to notify the parent. */
  if (cur->self_child_info != NULL) {
    struct child_info* ci = cur->self_child_info;
    ci->exit_status = status;
    sema_up(&ci->join_sema); // In case parent is joining on this thread
    sema_up(&ci->wait_sema); // In case parent is waiting on forked child
  }
  /* Clean up PCB resources */
  pcb_cleanup(cur->pcb);
  cur->pcb = NULL;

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
  process_activate(); // Activate the new page directory

  /* Open executable file. filesys_open with executable=true will call file_deny_write(). */
  file = filesys_open(file_name, true);
  if (file == NULL) {
    printf("load: %s: open failed\n", file_name);
    success = false;
    goto done;
  }
  /* Keep executable open in PCB so that writes remain denied for the lifetime of process. */
  if (t->pcb != NULL) {
    /* Close any previously held exe_file just in case (shouldn't normally happen). */
    if (t->pcb->exe_file != NULL) {
      file_close(t->pcb->exe_file);
    }
    t->pcb->exe_file = file;
    /* Do not call file_close(file) on success path; it will be closed in process_exit(). */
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
  if (!success) {
    /* On failure, close the file we opened (if any). */
    if (file != NULL) {
      file_close(file);
    }
    if (t->pcb != NULL) {
      t->pcb->exe_file = NULL;
    }
      
  }
  return success;
}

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

    #ifdef VM
    /* Add the page to the supplemental page table as a file-backed page. */
    struct supplemental_page_entry* spte = spt_install_file(&thread_current()->pcb->spt, upage, file, ofs,
                                                            page_read_bytes, writable);
    ofs += page_read_bytes;
    if (spte == NULL) {
      return false;
    }
    #else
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
    #endif

    /* Advance. */
    read_bytes -= page_read_bytes;
    zero_bytes -= page_zero_bytes;
    upage += PGSIZE;
  }
  return true;
}

/* Creates a minimal stack by mapping a zeroed page at the top of
   user virtual memory. 
                             +----------------+
                  0xbffffe7c |        3       |
                  0xbffffe78 |        2       |
                  0xbffffe74 |        1       |
                  0xbffffe70 | return address |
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
  #ifdef VM
  struct supplemental_page_entry* spte = allocate_stack_page();
  if (spte == NULL) {
    return false;
  }
  void* upage = spte->upage;
  #else
  void* upage = allocate_stack_page();
  #endif
  if (upage == NULL) {
    return false;
  }
  args->child_info->upage = upage;
  *esp = upage + PGSIZE;

  char* argv_addr[args->argc];
  int i;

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

  if ((int)((uintptr_t)*esp & 0xf) - sizeof(char*) < 0) {
    *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0);
  }

  /* Word align the stack pointer */
  *esp = (void*)((uintptr_t)(*esp) & 0xfffffff0);

  *esp -= sizeof(char*) * (3 - (args->argc + 2) % 4); // 4 bit, align for below

  *esp -= sizeof(char*); // 4 bit, argv[argc + 1] = NULL
  *(char**)*esp = NULL;

  for (i = args->argc - 1; i >= 0; i--) {
    *esp -= sizeof(char*); // 4 bit
    *(char**)*esp = argv_addr[i];
  }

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

  #ifdef VM
  frame_unpin(spte->frame);
  #endif

  uint32_t *ptr = (uint32_t *)*esp;

  return true;
}

#ifdef VM
/* Finds a free user virtual page for a new stack, allocates a
   physical page for it, and maps it. Returns the user virtual
   address of the page base on success, NULL on failure. */
static struct supplemental_page_entry* allocate_stack_page(void) {
  struct thread* t = thread_current();
  struct supplemental_page_table* spt = &t->pcb->spt;
  void* upage = ((uint8_t*)PHYS_BASE) - PGSIZE;
  while (spt_find(spt, upage) != NULL) {
    upage -= PGSIZE;
    if (upage < ((uint8_t*)PHYS_BASE) - (1 << 23)) {
      return NULL;
    }
  }
  struct supplemental_page_entry* spte = spt_install_zero(spt, upage, true);
  if (spte == NULL) {
    return NULL;
  }
  struct frame* f = frame_allocate();
  if (f == NULL) {
    spt_remove_entry(spt, spte);
    return NULL;
  }
  if (!install_page(upage, f->kpage, true)) {
    frame_unpin(f);
    spt_remove_entry(spt, spte);
    return NULL;
  }
  frame_attach(f, spte);
  spte->loaded = true;
  spte->swap_index = (size_t)-1;
  return spte;
}
#else
/* Finds a free user virtual page for a new stack, allocates a
   physical page for it, and maps it. Returns the user virtual
   address of the page base on success, NULL on failure. */
static void* allocate_stack_page(void) {
  void* kpage;
  /* Allocate a physical page for the stack. */
  kpage = palloc_get_page(PAL_USER | PAL_ZERO);
  if (kpage == NULL) {
    return NULL;
  }

  /* Find an available user virtual address for the stack. */
  void* upage = ((uint8_t*)PHYS_BASE) - PGSIZE;
  while (pagedir_get_page(thread_current()->pcb->pagedir, upage) != NULL) {
    upage -= PGSIZE;
    // Set a limit for stack allocation, e.g., 8MB total stack space for the process.
    if (upage < ((uint8_t*)PHYS_BASE) - (1 << 23)) {
      palloc_free_page(kpage);
      return NULL; // Out of stack space
    }
  }

  /* Install the page at the found address. */
  if (!install_page(upage, kpage, true)) {
    palloc_free_page(kpage);
    return NULL;
  }
  
  return upage; 
}

#endif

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
  stub_fun sf = args->stub;
  pthread_fun tf = args->fun;
  void* arg = args->arg;

  #ifdef VM
  struct supplemental_page_entry* spte = allocate_stack_page();
  if (spte == NULL) {
    return false;
  }
  void* upage = spte->upage;
  #else
  void* upage = allocate_stack_page();
  #endif
  if (upage == NULL) {
    return false;
  }
  args->child_info->upage = upage; // Store the stack pointer in child_info

  *esp = upage + PGSIZE;

  /* According to the cdecl calling convention, arguments are pushed
     onto the stack from right to left. For sf(tf, arg), the stack is:
        - fake return address
        - first argument (tf)
        - second argument (arg)
     The stack pointer then points to the top. */

  /* 1. Push the second argument (arg). */
  *esp -= sizeof(void*);
  *(void**)*esp = arg;

  /* 2. Push the first argument (tf). */
  *esp -= sizeof(pthread_fun);
  *(pthread_fun*)*esp = tf;

  /* 3. Push a fake return address. */
  *esp -= sizeof(void*);
  *(void**)*esp = NULL;

  /* Set the entry point to the stub function. */
  *eip = (void (*)(void))sf;

  #ifdef VM
  frame_unpin(spte->frame);
  #endif

  return true;
}

/* Starts a new thread with a new user stack running SF, which takes
   TF AND ARG as arguments on its user stack. This new thread may be
   scheduled (and may even exit) before pthread_execute () returns.
   Returns the new thread's TID or TID_ERROR if the thread cannot
   be created properly.

   This function will be implemented in Project 2: Multithreading and
   should be similar to process_execute (). For now, it does nothing.
   */
tid_t pthread_execute(stub_fun sf, pthread_fun tf, void* arg) {
  struct pthread_args* args = malloc(sizeof(struct pthread_args));
  if (args == NULL) {
    return TID_ERROR;
  }
  struct thread* cur = thread_current();
  args->magic = MAGIC; 
  args->fun = tf;
  args->stub = sf;
  args->arg = arg;
  args->pcb = cur->pcb; // current process control block

  /* Create a child_info struct for the new thread. */
  struct child_info* child_info = malloc(sizeof(struct child_info));
  args->child_info = child_info;
  if (child_info == NULL) {
    free(args);
    return TID_ERROR;
  }
  child_info->tid = TID_ERROR; // Will be set later
  child_info->parent_tid = cur->tid;
  child_info->is_process = false;
  child_info->waited = false;
  child_info->join_waited = false;
  child_info->is_forked_child = false;
  sema_init(&child_info->wait_sema, 0);
  sema_init(&child_info->join_sema, 0);
  lock_init(&child_info->join_lock);

  tid_t tid = thread_create("pthread", PRI_DEFAULT, start_pthread, args);

  if (tid == TID_ERROR) {
    free(args);
    free(child_info);
    return TID_ERROR;
  }

  /* Set child's TID and link it to its info block. */
  child_info->tid = tid;
  struct thread* child_thread = get_thread_by_tid(tid);
  if (child_thread != NULL) {
    child_thread->self_child_info = child_info;
  }

  /* Add child to parent's list. */
  lock_acquire(&cur->pcb->child_lock);
  list_push_back(&cur->pcb->child_infos, &child_info->elem);
  lock_release(&cur->pcb->child_lock);

  return tid;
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
  t->pcb->ref_count++;
  
  process_activate(); // activate the process's page directory

  /* Initialize interrupt frame. */
  memset(&if_, 0, sizeof if_);
  if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
  if_.cs = SEL_UCSEG;
  if_.eflags = FLAG_IF | FLAG_MBS;
  if (!setup_thread(&if_.eip, &if_.esp, args)) {
    free(args);
    // Since setup failed, we must exit.
    // The parent will not be signaled, and will hang if it joins.
    // A more robust implementation would signal failure.
    pthread_exit();
  }

  free(args);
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
  struct thread* cur = thread_current();

  if (cur->pcb == NULL || tid == cur->tid) {
    return TID_ERROR;
  }

  struct thread* target = get_thread_by_tid(tid);
  struct child_info* child_info = NULL;
  bool joining_main = (cur->pcb->main_thread != NULL && tid == cur->pcb->main_thread->tid);

  if (target != NULL && target->pcb != NULL) {
    if (target->pcb != cur->pcb) {
      return TID_ERROR;
    }
    child_info = target->self_child_info;
  } else {
    /* Target may have already exited; search the process's child list. */
    lock_acquire(&cur->pcb->child_lock);
    struct list_elem* e;
    for (e = list_begin(&cur->pcb->child_infos); e != list_end(&cur->pcb->child_infos); e = list_next(e)) {
      struct child_info* ci = list_entry(e, struct child_info, elem);
      if (ci->tid == tid) {
        child_info = ci;
        break;
      }
    }
    lock_release(&cur->pcb->child_lock);
    if (child_info == NULL) {
      return TID_ERROR;
    }
  }

  if (child_info == NULL) {
    return TID_ERROR;
  }

  if (!joining_main && child_info->is_process) {
    /* Cannot join another process. */
    return TID_ERROR;
  }

  lock_acquire(&child_info->join_lock);
  if (child_info->join_waited) {
    lock_release(&child_info->join_lock);
    return TID_ERROR;
  }
  child_info->join_waited = true;
  lock_release(&child_info->join_lock);

  sema_down(&child_info->join_sema);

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

  /* If this is the main thread, we must wait for all children to exit. */
  if (t->pcb != NULL && t->pcb->main_thread == t) {
    pthread_exit_main();
    NOT_REACHED();
  }

  thread_cleanup_stack(t);

  if (!pcb_cleanup(t->pcb)) {
    thread_exit();
  }

  /* Use the self_child_info pointer to notify the parent. */
  if (t->self_child_info != NULL) {
    struct child_info* ci = t->self_child_info;
    ci->exit_status = t->exit_status; // Use thread's own exit_status
    sema_up(&ci->wait_sema);
    sema_up(&ci->join_sema);
  }

  thread_exit();
}

/* Only to be used when the main thread explicitly calls pthread_exit.
   The main thread should wait on all threads in the process to
   terminate properly, before exiting itself. When it exits itself, it
   must terminate the process in addition to all necessary duties in
   pthread_exit.

   This function will be implemented in Project 2: Multithreading. For
   now, it does nothing. */
void pthread_exit_main(void) {
  struct thread* cur = thread_current();
  struct process* pcb = cur->pcb;

  /* Allow any thread attempting to join the main thread to proceed. */
  if (cur->self_child_info != NULL) {
    struct child_info* self_info = cur->self_child_info;
    self_info->exit_status = cur->exit_status;
    sema_up(&self_info->join_sema);
  }

  while (true) {
    struct child_info* target_info = NULL;

    lock_acquire(&pcb->child_lock);
    struct list_elem* e;
    for (e = list_begin(&pcb->child_infos); e != list_end(&pcb->child_infos); e = list_next(e)) {
      struct child_info* ci = list_entry(e, struct child_info, elem);
      if (ci->is_process) {
        continue;
      }
      lock_acquire(&ci->join_lock);
      bool already_joined = ci->join_waited;
      lock_release(&ci->join_lock);
      if (!already_joined) {
        target_info = ci;
        break;
      }
    }
    lock_release(&pcb->child_lock);

    if (target_info == NULL) {
      break;
    }

    lock_acquire(&target_info->join_lock);
    if (target_info->join_waited) {
      lock_release(&target_info->join_lock);
      continue;
    }
    target_info->join_waited = true;
    lock_release(&target_info->join_lock);

    sema_down(&target_info->join_sema);
  }
  process_exit(cur->exit_status);
}

static bool pcb_cleanup(struct process* pcb) {
  if (pcb == NULL) {
    return false;
  }

  pcb->ref_count--;
  if (pcb->ref_count > 0) {
    return true;
  }

  /* Clean up all child_info structures. */
  struct list* child_list = &pcb->child_infos;
  while (!list_empty(child_list)) {
    struct list_elem* e = list_pop_front(child_list);
    struct child_info* ci = list_entry(e, struct child_info, elem);
    free(ci);
  }

  /* Close all open files. */
  for (int i = 2; i < 128; i++) {
    if (pcb->fd_table[i] != NULL) {
      file_close(pcb->fd_table[i]);
      pcb->fd_table[i] = NULL;
    }
  }

  /* Close the executable file held open to deny writes during execution. */
  if (pcb->exe_file != NULL) {
    file_close(pcb->exe_file);
    pcb->exe_file = NULL;
  }

  /* Reset user synchronization metadata. */
  for (int i = 0; i < 64; i++) {
    pcb->lock_used[i] = false;
    pcb->sema_used[i] = false;
  }

  #ifdef VM
  for (int i = 0; i < MAX_MMAPS; i++) {
    if (pcb->mmap_list[i] != NULL) {
      munmap(pcb->mmap_list[i]->mmap_id, pcb);
    }
  }
  /* Destroy the supplemental page table. */
  spt_destroy(&pcb->spt);
  #endif

  uint32_t* pd = NULL;
  pd = pcb->pagedir;
  pcb->pagedir = NULL;
  if (pd != NULL) {
    pagedir_activate(NULL);
    pagedir_destroy(pd);
  }

  free(pcb);
  return false;
}

static void thread_cleanup_stack(struct thread* t) {
  if (t == NULL || t->self_child_info == NULL || t->self_child_info->upage == NULL) {
    return;
  }

  void* upage = t->self_child_info->upage;
  struct process* pcb = t->pcb;

#ifdef VM
  struct supplemental_page_entry* spte = spt_find(&pcb->spt, upage);
  if (spte != NULL) {
    frame_detach(spte);
    spt_remove_entry(&pcb->spt, spte);
  }
#else
  uint8_t* kpage = pagedir_get_page(pcb->pagedir, upage);
  if (kpage != NULL) {
    pagedir_clear_page(pcb->pagedir, upage);
    palloc_free_page(kpage);
  }
#endif
}