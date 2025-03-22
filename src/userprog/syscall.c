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

static void syscall_handler(struct intr_frame*);

void syscall_init(void) { intr_register_int(0x30, 3, INTR_ON, syscall_handler, "syscall"); }

static int practice(int i) {
  return i + 1;
}

static void halt(void) {
  shutdown_power_off();
}

static void exit(int status) {
  printf("%s: exit(%d)\n", thread_current()->pcb->process_name, status);
  process_exit();
}

static pid_t exec(const char* cmd_line) {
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
  return -1;
}

static bool create(const char* file, unsigned initial_size) {
  return filesys_create(file, initial_size);
}

static bool remove(const char* file) {
  return filesys_remove(file);
}

static int open(const char* file) {
  struct file* f = filesys_open(file);
  if (f == NULL) {
    return -1;
  }
  return setup_fd(f);
}

static int filesize(int fd) {
  return file_length(get_file(fd));
}

static int read(int fd, void* buffer, unsigned size) {
  struct file* file = get_file(fd);
  if (file == NULL) {
    return -1;
  }
  return file_read(file, buffer, size);
}

static int write(int fd, const void* buffer, unsigned size) {
  if (fd == 1) {
    putbuf(buffer, size);
    return size;
  }
  struct file* file = get_file(fd);
  if (file == NULL) {
    return -1;
  }
  return file_write(file, buffer, size);
}

static void seek(int fd, unsigned position) {
  file_seek(get_file(fd), position);
}

static int tell(int fd) {
  return file_tell(get_file(fd));
}

static void close(int fd) {
  file_close(get_file(fd));
}

static void syscall_handler(struct intr_frame* f UNUSED) {
  uint32_t* args = ((uint32_t*)f->esp);

  /*
   * The following print statement, if uncommented, will print out the syscall
   * number whenever a process enters a system call. You might find it useful
   * when debugging. It will cause tests to fail, however, so you should not
   * include it in your final submission.
   */

  /* printf("System call number: %d\n", args[0]); */

  if (args[0] == SYS_EXIT) {// 1
    f->eax = args[1];
    // printf("System call number: %d\n", args[0]);
    exit(args[1]);
  } else if (args[0] == SYS_PRACTICE) {// 13
    f->eax = practice(args[1]);
    printf("System call number: %d\n", args[0]);
    printf("Practice syscall: %d\n", f->eax);
  } else if (args[0] == SYS_HALT) {// 0
    printf("System call number: %d\n", args[0]);
    halt();
  } else if (args[0] == SYS_EXEC) {// 3
    f->eax = exec((const char*)args[1]);
    printf("System call number: %d\n", args[0]);
  } else if (args[0] == SYS_WAIT) {// 4
    f->eax = wait(args[1]);
    printf("System call number: %d\n", args[0]);
  } else if (args[0] == SYS_FORK) {// 25
    f->eax = fork();
    printf("System call number: %d\n", args[0]);
  } else if (args[0] == SYS_CREATE) {// 4
    f->eax = create((const char*)args[1], args[2]);
    printf("System call number: %d\n", args[0]);
  } else if (args[0] == SYS_REMOVE) {// 5
    f->eax = remove((const char*)args[1]);
    printf("System call number: %d\n", args[0]);

  } else if (args[0] == SYS_OPEN) {// 6
    printf("System call number: %d\n", args[0]);
    f->eax = open((const char*)args[1]);
  } else if (args[0] == SYS_FILESIZE) {// 7
    printf("System call number: %d\n", args[0]);
    f->eax = filesize(args[1]);
  } else if (args[0] == SYS_READ) {// 8
    printf("System call number: %d\n", args[0]);
    f->eax = read(args[1], (void*)args[2], args[3]);
  } else if (args[0] == SYS_WRITE) {// 9
    // printf("System call number: %d\n", args[0]);
    f->eax = write(args[1], (const void*)args[2], args[3]);
  } else if (args[0] == SYS_SEEK) {// 10
    printf("System call number: %d\n", args[0]);
    seek(args[1], args[2]);
  } else if (args[0] == SYS_TELL) {// 11
    printf("System call number: %d\n", args[0]);
    f->eax = tell(args[1]);
  } else if (args[0] == SYS_CLOSE) {// 12
    printf("System call number: %d\n", args[0]);
    close(args[1]);
  } else {
    printf("Unknown system call number: %d\n", args[0]);
    thread_exit();
  }
}
