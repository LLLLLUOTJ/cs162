#include "userprog/syscall.h"
#include <stdio.h>
#include <syscall-nr.h>
#include <stdint.h>
#include <stdbool.h>
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "userprog/process.h"
#include "devices/shutdown.h"
#include "devices/input.h"
#include "filesys/filesys.h"
#include "filesys/file.h"
#include "lib/kernel/console.h"
#include "threads/malloc.h"
#include "threads/vaddr.h"
#include <stdlib.h>
#include <string.h>
#include "userprog/pagedir.h"

#ifdef VM
#include "vm/page.h"
#endif

static void syscall_handler(struct intr_frame*);
static void exit(int status);

void syscall_init(void) { intr_register_int(0x30, 3, INTR_ON, syscall_handler, "syscall"); }

static bool validate_user_buffer(const void* ptr, size_t size);
static bool validate_user_byte(const void* ptr);
static void ensure_user_word(const void* ptr);
static void ensure_user_byte(const void* ptr);
static void ensure_user_buffer(const void* ptr, size_t size);

static bool isdir(int fd);

static bool validate_user_buffer(const void* ptr, size_t size) {
  struct thread* cur = thread_current();
  if (size == 0) {
    return true;
  }
  if (cur->pcb == NULL || cur->pcb->pagedir == NULL || ptr == NULL) {
    return false;
  }

  uintptr_t start = (uintptr_t)ptr;
  uintptr_t end = start + size - 1;

  if (end < start) {
    return false;
  }

  if (!is_user_vaddr((void*)start) || !is_user_vaddr((void*)end)) {
    return false;
  }

  uintptr_t page_start = (uintptr_t)pg_round_down((const void*)start);
  uintptr_t page_end = (uintptr_t)pg_round_down((const void*)end);

  for (uintptr_t page = page_start;; page += PGSIZE) {
    if (pagedir_get_page(cur->pcb->pagedir, (const void*)page) == NULL) {
      #ifdef VM
      if (spt_find(&cur->pcb->spt, (const void*)page) == NULL) {
        return false;
      }
      #else
      return false;
      #endif
    }
    if (page == page_end) {
      break;
    }
  }

  return true;
}

static bool validate_flow(const void* ptr, size_t size) {
  struct thread* cur = thread_current();
  if (size == 0) {
    return true;
  }
  if (cur->pcb == NULL || cur->pcb->pagedir == NULL || ptr == NULL) {
    return true;
  }

  uintptr_t start = (uintptr_t)ptr;
  uintptr_t end = start + size - 1;

  if (is_user_vaddr((void*)start - 4 * sizeof(uint32_t)) && !is_user_vaddr((void*)end)) {
    return false;
  }

  return true;
}

static bool validate_user_byte(const void* ptr) {
  return validate_user_buffer(ptr, sizeof(uint8_t));
}

static void ensure_user_buffer(const void* ptr, size_t size) {
  if (!validate_user_buffer(ptr, size)) {
    exit(-1);
  }
}

static void ensure_user_word(const void* ptr) {
  ensure_user_buffer(ptr, sizeof(uint32_t));
}

static void ensure_user_byte(const void* ptr) {
  ensure_user_buffer(ptr, sizeof(uint8_t));
}

static int practice(int i) {
  return i + 1;
}

/* User lock management functions */
static int allocate_user_lock(void) {
  struct thread* cur = thread_current();
  if (cur->pcb == NULL) return -1;
  
  lock_acquire(&cur->pcb->lock_table_lock);
  for (int i = 0; i < MAX_LOCKS; i++) {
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
  if (cur->pcb == NULL || lock_id < 0 || lock_id >= MAX_LOCKS) return NULL;
  if (!cur->pcb->lock_used[lock_id]) return NULL;
  return &cur->pcb->user_locks[lock_id];
}

static int allocate_user_sema(void) {
  struct thread* cur = thread_current();
  if (cur->pcb == NULL) return -1;

  lock_acquire(&cur->pcb->sema_table_lock);
  for (int i = 0; i < MAX_SEMAPHORES; i++) {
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
  if (cur->pcb == NULL || sema_id < 0 || sema_id >= MAX_SEMAPHORES) {
    return NULL;
  }
  if (!cur->pcb->sema_used[sema_id])
    return NULL;
  return &cur->pcb->user_semas[sema_id];
}

static void halt(void) {
  shutdown_power_off();
}

static void exit(int status) {
  thread_current()->pcb->main_thread->exit_status = status;
  process_exit(status);
}

static pid_t exec(const char* cmd_line) {
  ensure_user_byte(cmd_line);
  ensure_user_buffer(cmd_line, 4); // at least null terminator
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
  ensure_user_byte(file);
  if (file == NULL) {
    exit(-1);
  }
  return filesys_create(file, initial_size);
}

static bool remove(const char* file) {
  ensure_user_byte(file);
  return filesys_remove(file);
}

static int open(const char* file) {
  if (!validate_flow(file, 1)) {
    return -1;
  }
  ensure_user_byte(file);
  if (file[0] == '\0') {
    return -1;
  }
  struct file* f = filesys_open(file, false);
  if (f == NULL) {
    return -1;
  }
  int fd = setup_fd(f);
  if (fd == -1) {
    file_close(f);
    return -1;
  }
  if (isdir(fd)) {
    inode_deny_write(file_get_inode(f));
  }
  return fd;
}

static int filesize(int fd) {
  return file_length(get_file(fd));
}

static int read(int fd, void* buffer, unsigned size) {
  if (!validate_user_buffer(buffer, size)) {
    exit(-1);
  }

  if (size == 0) {
    return 0;
  }

  if (fd == 0) {
    uint8_t* dst = buffer;
    for (unsigned i = 0; i < size; i++) {
      dst[i] = input_getc();
    }
    return (int)size;
  }

  if (fd < 0 || fd >= 128) {
    return -1;
  }

  if (isdir(fd)) {
    return -1;
  }

  struct file* file = get_file(fd);
  if (file == NULL || buffer == NULL) {
    return -1;
  }

  void* bounce = malloc(size);
  if (bounce == NULL) {
    exit(-1);
  }

  int bytes_read = file_read(file, bounce, size);
  if (bytes_read > 0) {
    memcpy(buffer, bounce, (size_t)bytes_read);
  }

  free(bounce);
  return bytes_read;
}

static int write(int fd, const void* buffer, unsigned size) {
  if (!validate_user_buffer(buffer, size)) {
    exit(-1);
  }
  if (fd == 1) {
    putbuf(buffer, size);
    return size;
  }
  if (isdir(fd)) {
    return -1;
  }
  struct file* file = get_file(fd);
  if (file == NULL) {
    exit(-1);
  }
  if (size == 0) {
    return 0;
  }

  void* bounce = malloc(size);
  if (bounce == NULL) {
    exit(-1);
  }

  memcpy(bounce, buffer, size);
  int bytes_written = file_write(file, bounce, size);
  free(bounce);
  if (bytes_written < 0) {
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


static int sys_mmap(int fd, void* addr) {
  #ifdef VM
  if (addr == NULL || pg_ofs(addr) != 0) {
    return -1;
  }
  return mmap(fd, addr);
  #endif
  return -1;
}

static void sys_munmap(int mmap_id) {
  #ifdef VM
  struct thread* cur = thread_current();
  if (mmap_id < 0 || mmap_id >= MAX_MMAPS) {
    return;
  }
  munmap(mmap_id, cur->pcb);
  #endif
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

static bool chdir(const char* dir) {
  ensure_user_byte(dir);
  return filesys_chdir(dir);
}

static bool mkdir(const char* dir) {
  ensure_user_byte(dir);
  return filesys_create_dir(dir);
}

static bool readdir(int fd, char* name) {
  ensure_user_byte(name);
  if (!isdir(fd)) {
    return false;
  }
  struct file* f = get_file(fd);
  if (f == NULL) {
    return false;
  }
  return filesys_readdir(f, name);
}

static bool isdir(int fd) {
  struct file* f = get_file(fd);
  if (f == NULL) {
    return false;
  }
  return filesys_isdir(f);
}

static int inumber(int fd) {
  struct file* f = get_file(fd);
  if (f == NULL) {
    return -1;
  }
  return filesys_inumber(f);
}

static void syscall_handler(struct intr_frame* f) {
  ensure_user_word(f->esp);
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
    ensure_user_word(args + 1);
    f->eax = args[1];
    exit(args[1]);
  } else if (args[0] == SYS_PRACTICE) { // 13
    ensure_user_word(args + 1);
    f->eax = practice(args[1]);
  } else if (args[0] == SYS_HALT) { // 0
    halt();
  } else if (args[0] == SYS_EXEC) { // 2
    ensure_user_word(args + 1);
    f->eax = exec((const char*)args[1]);
  } else if (args[0] == SYS_WAIT) { // 3
    ensure_user_word(args + 1);
    if (args[1] < 0) {
      f->eax = -1;
      return;
    }
    f->eax = wait(args[1]);
  } else if (args[0] == SYS_FORK) { // 25
    f->eax = fork();
  } else if (args[0] == SYS_CREATE) { // 4
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    f->eax = create((const char*)args[1], args[2]);
  } else if (args[0] == SYS_REMOVE) { // 5
    ensure_user_word(args + 1);
    f->eax = remove((const char*)args[1]);
  } else if (args[0] == SYS_OPEN) { // 6
    ensure_user_word(args + 1);
    f->eax = open((const char*)args[1]);
  } else if (args[0] == SYS_FILESIZE) { // 7
    ensure_user_word(args + 1);
    f->eax = filesize(args[1]);
  } else if (args[0] == SYS_READ) { // 8
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    ensure_user_word(args + 3);
    f->eax = read(args[1], (void*)args[2], args[3]);
  } else if (args[0] == SYS_WRITE) { // 9
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    ensure_user_word(args + 3);
    f->eax = write(args[1], (const void*)args[2], args[3]);
  } else if (args[0] == SYS_SEEK) { // 10
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    seek(args[1], args[2]);
  } else if (args[0] == SYS_TELL) { // 11
    ensure_user_word(args + 1);
    f->eax = tell(args[1]);
  } else if (args[0] == SYS_CLOSE) { // 12
    ensure_user_word(args + 1);
    close(args[1]);
  } else if (args[0] == SYS_PT_CREATE) { // 14
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    ensure_user_word(args + 3);
    f->eax = sys_pthread_create((stub_fun)args[1], (pthread_fun)args[2], (const void*)args[3]);
  } else if (args[0] == SYS_PT_EXIT) { // 15
    process_exit_thread();
  } else if (args[0] == SYS_PT_JOIN) { // 16
    ensure_user_word(args + 1);
    f->eax = sys_pthread_join((tid_t)args[1]);
  } else if (args[0] == SYS_LOCK_INIT) { // 17
    ensure_user_word(args + 1);
    if (!validate_user_byte((void*)args[1])) {
      f->eax = false;
      return;
    }
    int lock_id = allocate_user_lock();
    if (lock_id >= 0) {
      *(char*)args[1] = (char)lock_id; /* Store lock ID in user space */
      f->eax = true;
    } else {
      f->eax = false;
    }
  } else if (args[0] == SYS_LOCK_ACQUIRE) { // 18
    ensure_user_word(args + 1);
    if (!validate_user_byte((void*)args[1])) {
      f->eax = false;
      return;
    }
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
    ensure_user_word(args + 1);
    if (!validate_user_byte((void*)args[1])) {
      f->eax = false;
      return;
    }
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
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    if (!validate_user_byte((void*)args[1])) {
      f->eax = false;
      return;
    }
    if ((int)args[2] < 0) {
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
    ensure_user_word(args + 1);
    if (!validate_user_byte((void*)args[1])) {
      f->eax = false;
      return;
    }
    int sema_id = (int)(*(unsigned char*)args[1]);
    struct semaphore* sema = get_user_sema(sema_id);
    if (sema == NULL) {
      f->eax = false;
    } else {
      sema_down(sema);
      f->eax = true;
    }
  } else if (args[0] == SYS_SEMA_UP) { // 22
    ensure_user_word(args + 1);
    if (!validate_user_byte((void*)args[1])) {
      f->eax = false;
      return;
    }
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
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    f->eax = sys_mmap(args[1], (void*)args[2]);
  } else if (args[0] == SYS_MUNMAP) { // Project 3, not implemented yet
    ensure_user_word(args + 1);
    sys_munmap(args[1]);
  } else if (args[0] == SYS_CHDIR) { // Project 4, not implemented yet
    ensure_user_word(args + 1);
    f->eax = chdir((const char*)args[1]);
  } else if (args[0] == SYS_MKDIR) { // Project 4, not implemented yet
    ensure_user_word(args + 1);
    f->eax = mkdir((const char*)args[1]);
  } else if (args[0] == SYS_READDIR) { // Project 4, not implemented yet
    ensure_user_word(args + 1);
    ensure_user_word(args + 2);
    f->eax = readdir(args[1], (char*)args[2]);
  } else if (args[0] == SYS_ISDIR) { // Project 4, not implemented yet
    ensure_user_word(args + 1);
    f->eax = isdir(args[1]);
  } else if (args[0] == SYS_INUMBER) { // Project 4, not implemented yet
    ensure_user_word(args + 1);
    f->eax = inumber(args[1]);
  }
  else {
    printf("Unknown system call number: %d\n", args[0]);
    exit(-1);
  }
}
