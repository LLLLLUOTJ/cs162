#include "userprog/syscall.h"
#include <stdio.h>
#include <syscall-nr.h>
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "userprog/process.h"
#include "devices/shutdown.h"
#include "filesys/filesys.h"
#include "filesys/file.h"
#include "lib/kernel/console.h"
#include "threads/vaddr.h"
#include <stdlib.h>
#include "userprog/pagedir.h"

static void syscall_handler(struct intr_frame*);
static void exit(int status);

void syscall_init(void) { intr_register_int(0x30, 3, INTR_ON, syscall_handler, "syscall"); }

static void is_valid_pointer(const void* ptr) {
  if (ptr == NULL || !is_user_vaddr(ptr) || pagedir_get_page(thread_current()->pcb->pagedir, ptr) == (void*)NULL) {
    exit(-1);
  }
}

static bool is_pointer_valid(const void* ptr) {
  return ptr != NULL && is_user_vaddr(ptr) && pagedir_get_page(thread_current()->pcb->pagedir, ptr) != NULL;
}

static int practice(int i) {
  return i + 1;
}

/* User lock management functions */
static int allocate_user_lock(void) {
  struct thread* cur = thread_current();
  if (cur->pcb == NULL) return -1;
  
  lock_acquire(&cur->pcb->lock_table_lock);
  for (int i = 0; i < 64; i++) {
    if (!cur->pcb->lock_used[i]) {
      cur->pcb->lock_used[i] = true;
      lock_init(&cur->pcb->user_locks[i]);
      lock_release(&cur->pcb->lock_table_lock);
      return i; /* Return lock ID starting from 0 */
    }
  }
  lock_release(&cur->pcb->lock_table_lock);
  return -1; /* No available locks */
}

static struct lock* get_user_lock(int lock_id) {
  struct thread* cur = thread_current();
  if (cur->pcb == NULL || lock_id < 0 || lock_id >= 64) return NULL;
  if (!cur->pcb->lock_used[lock_id]) return NULL;
  return &cur->pcb->user_locks[lock_id];
}

static void free_user_lock(int lock_id) {
  struct thread* cur = thread_current();
  if (cur->pcb == NULL || lock_id < 0 || lock_id >= 64) return;
  
  lock_acquire(&cur->pcb->lock_table_lock);
  cur->pcb->lock_used[lock_id] = false;
  lock_release(&cur->pcb->lock_table_lock);
}

static int allocate_user_sema(void) {
  struct thread* cur = thread_current();
  if (cur->pcb == NULL) return -1;

  lock_acquire(&cur->pcb->sema_table_lock);
  for (int i = 0; i < 64; i++) {
    if (!cur->pcb->sema_used[i]) {
      cur->pcb->sema_used[i] = true;
      lock_release(&cur->pcb->sema_table_lock);
      return i;
    }
  }
  lock_release(&cur->pcb->sema_table_lock);
  return -1;
}

static struct semaphore* get_user_sema(int sema_id) {
  struct thread* cur = thread_current();
  if (cur->pcb == NULL || sema_id < 0 || sema_id >= 64)
    return NULL;
  if (!cur->pcb->sema_used[sema_id])
    return NULL;
  return &cur->pcb->user_semas[sema_id];
}

static void halt(void) {
  shutdown_power_off();
}

static void exit(int status) {
  printf("%s: exit(%d)\n", thread_current()->pcb->process_name, status);
  thread_current()->exit_status = status;
  process_exit(status);
  // pthread_exit();
}

static pid_t exec(const char* cmd_line) {
  is_valid_pointer(cmd_line);
  pid_t pid = process_execute(cmd_line);
  if (pid == TID_ERROR) {
    return -1;
  }
  return pid;
}

static int wait(pid_t pid) {
  return process_wait(pid);
}

static pid_t fork(void) {
  return process_fork();
}

static bool create(const char* file, unsigned initial_size) {
  is_valid_pointer(file);
  if (file == NULL) {
    exit(-1);
  }
  return filesys_create(file, initial_size);
}

static bool remove(const char* file) {
  is_valid_pointer(file);
  return filesys_remove(file);
}

static int open(const char* file) {
  is_valid_pointer(file);
  struct file* f = filesys_open(file, false);
  if (f == NULL) {
    return -1;
  }
  return setup_fd(f);
}

static int filesize(int fd) {
  return file_length(get_file(fd));
}

static int read(int fd, void* buffer, unsigned size) {
  is_valid_pointer(buffer);
  struct file* file = get_file(fd);
  if (file == NULL || buffer == NULL) {
    return -1;
  }
  return file_read(file, buffer, size);
}

static int write(int fd, const void* buffer, unsigned size) {
  is_valid_pointer(buffer);
  if (fd == 1) {
    putbuf(buffer, size);
    return size;
  }
  struct file* file = get_file(fd);
  if (file == NULL) {
    return -1;
  }
  int bytes_written = file_write(file, buffer, size);
  if (bytes_written == -1) {
    exit(-1);
  }
  return bytes_written;
}

static void seek(int fd, unsigned position) {
  file_seek(get_file(fd), position);
}

static int tell(int fd) {
  return file_tell(get_file(fd));
}

static void close(int fd) {
  if (fd < 2 || fd >= 128) {
    return;
  }
  struct process* pcb = thread_current()->pcb;
  lock_acquire(&pcb->fd_lock);
  struct file* f = pcb->fd_table[fd];
  if (f) {
    file_close(f);
    pcb->fd_table[fd] = NULL;
    pcb->fd_count--;
  }
  lock_release(&pcb->fd_lock);
}

static tid_t sys_pthread_create(stub_fun sfun, pthread_fun tfun, const void* arg) {
  return pthread_execute(sfun, tfun, (void*)arg);
}

static void process_exit_thread(void) {
  pthread_exit();
}

static tid_t sys_pthread_join(tid_t tid) {
  return pthread_join(tid);
}

static void syscall_handler(struct intr_frame* f) {
  is_valid_pointer(f->esp);
  uint32_t* args = ((uint32_t*)f->esp);
  thread_current()->if_saved = *f;

  /*
   * The following print statement, if uncommented, will print out the syscall
   * number whenever a process enters a system call. You might find it useful
   * when debugging. It will cause tests to fail, however, so you should not
   * include it in your final submission.
   */

  /* printf("System call number: %d\n", args[0]); */
  // printf("System call number: %d\n", args[0]);

  if (args[0] == SYS_EXIT) { // 1
    is_valid_pointer(args + 1);
    f->eax = args[1];
    exit(args[1]);
  } else if (args[0] == SYS_PRACTICE) { // 13
    is_valid_pointer(args + 1);
    f->eax = practice(args[1]);
  } else if (args[0] == SYS_HALT) { // 0
    halt();
  } else if (args[0] == SYS_EXEC) { // 2
    is_valid_pointer(args + 1);
    f->eax = exec((const char*)args[1]);
  } else if (args[0] == SYS_WAIT) { // 3
    is_valid_pointer(args + 1);
    f->eax = wait(args[1]);
  } else if (args[0] == SYS_FORK) { // 25
    f->eax = fork();
  } else if (args[0] == SYS_CREATE) { // 4
    is_valid_pointer(args + 1);
    is_valid_pointer(args + 2);
    f->eax = create((const char*)args[1], args[2]);
  } else if (args[0] == SYS_REMOVE) { // 5
    is_valid_pointer(args + 1);
    f->eax = remove((const char*)args[1]);
  } else if (args[0] == SYS_OPEN) { // 6
    is_valid_pointer(args + 1);
    f->eax = open((const char*)args[1]);
  } else if (args[0] == SYS_FILESIZE) { // 7
    is_valid_pointer(args + 1);
    f->eax = filesize(args[1]);
  } else if (args[0] == SYS_READ) { // 8
    is_valid_pointer(args + 1);
    is_valid_pointer(args + 2);
    is_valid_pointer(args + 3);
    f->eax = read(args[1], (void*)args[2], args[3]);
  } else if (args[0] == SYS_WRITE) { // 9
    is_valid_pointer(args + 1);
    is_valid_pointer(args + 2);
    is_valid_pointer(args + 3);
    f->eax = write(args[1], (const void*)args[2], args[3]);
  } else if (args[0] == SYS_SEEK) { // 10
    is_valid_pointer(args + 1);
    is_valid_pointer(args + 2);
    seek(args[1], args[2]);
  } else if (args[0] == SYS_TELL) { // 11
    is_valid_pointer(args + 1);
    f->eax = tell(args[1]);
  } else if (args[0] == SYS_CLOSE) { // 12
    is_valid_pointer(args + 1);
    close(args[1]);
  } else if (args[0] == SYS_PT_CREATE) { // 14
    f->eax = sys_pthread_create((stub_fun)args[1], (pthread_fun)args[2], (const void*)args[3]);
  } else if (args[0] == SYS_PT_EXIT) { // 15
    process_exit_thread();
  } else if (args[0] == SYS_PT_JOIN) { // 16
    f->eax = sys_pthread_join((tid_t)args[1]);
  } else if (args[0] == SYS_LOCK_INIT) { // 17
    if (!is_pointer_valid((void*)args[1])) {
      f->eax = false;
    } else {
      int lock_id = allocate_user_lock();
      if (lock_id >= 0) {
        *(char*)args[1] = (char)lock_id; /* Store lock ID in user space */
        f->eax = true;
      } else {
        f->eax = false;
      }
    }
  } else if (args[0] == SYS_LOCK_ACQUIRE) { // 18
    is_valid_pointer((void*)args[1]);
    int lock_id = (int)(*(char*)args[1]);
    struct lock* lock = get_user_lock(lock_id);
    if (lock == NULL || lock_held_by_current_thread(lock)) {
      /* Double acquire - this should fail, exit with error */
      f->eax = false;
    } else {
      lock_acquire(lock);
      f->eax = true; /* Success */
    }
  } else if (args[0] == SYS_LOCK_RELEASE) { // 19
    is_valid_pointer((void*)args[1]);
    int lock_id = (int)(*(char*)args[1]);
    struct lock* lock = get_user_lock(lock_id);
    if (lock != NULL) {
      /* Check if current thread holds this lock */
      if (!lock_held_by_current_thread(lock)) {
        /* Double release or releasing unowned lock - this should fail */
        f->eax = false;
      } else {
        lock_release(lock);
        f->eax = true; /* Success */
      }
    } else {
      f->eax = false; /* Invalid lock */
    }
  } else if (args[0] == SYS_SEMA_INIT) { // 20
    if (!is_pointer_valid((void*)args[1]) || (int)args[2] < 0) {
      f->eax = false;
    } else {
      int sema_id = allocate_user_sema();
      if (sema_id >= 0) {
        struct semaphore* sema = &thread_current()->pcb->user_semas[sema_id];
        sema_init(sema, args[2]);
        *(char*)args[1] = (char)sema_id;
        f->eax = true;
      } else {
        f->eax = false;
      }
    }
  } else if (args[0] == SYS_SEMA_DOWN) { // 21
    is_valid_pointer((void*)args[1]);
    int sema_id = (int)(*(unsigned char*)args[1]);
    struct semaphore* sema = get_user_sema(sema_id);
    if (sema == NULL) {
      f->eax = false;
    } else {
      sema_down(sema);
      f->eax = true;
    }
  } else if (args[0] == SYS_SEMA_UP) { // 22
    is_valid_pointer((void*)args[1]);
    int sema_id = (int)(*(unsigned char*)args[1]);
    struct semaphore* sema = get_user_sema(sema_id);
    if (sema == NULL) {
      f->eax = false;
    } else {
      sema_up(sema);
      f->eax = true;
    }
  } else if (args[0] == SYS_GET_TID) { // 23
    f->eax = thread_current()->tid;
  } else if (args[0] == SYS_MMAP) { // Project 3, not implemented yet
    f->eax = -1; // Not implemented
  } else if (args[0] == SYS_MUNMAP) { // Project 3, not implemented yet
    f->eax = -1; // Not implemented
  } else if (args[0] == SYS_CHDIR || args[0] == SYS_MKDIR || args[0] == SYS_READDIR || args[0] == SYS_ISDIR || args[0] == SYS_INUMBER) {
    f->eax = -1; // Not implemented yet, but you can add these later.
  }
  else {
    printf("Unknown system call number: %d\n", args[0]);
    exit(-1);
  }
}
