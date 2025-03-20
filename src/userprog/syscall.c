#include "userprog/syscall.h"
#include <stdio.h>
#include <syscall-nr.h>
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "userprog/process.h"
#include "devices/shutdown.h"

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

static void syscall_handler(struct intr_frame* f UNUSED) {
  uint32_t* args = ((uint32_t*)f->esp);

  /*
   * The following print statement, if uncommented, will print out the syscall
   * number whenever a process enters a system call. You might find it useful
   * when debugging. It will cause tests to fail, however, so you should not
   * include it in your final submission.
   */

  /* printf("System call number: %d\n", args[0]); */

  if (args[0] == SYS_EXIT) {
    f->eax = args[1];
    printf("System call number: %d\n", args[0]);
    exit(args[1]);
  } else if (args[0] == SYS_PRACTICE) {
    f->eax = practice(args[1]);
    printf("System call number: %d\n", args[0]);
    printf("Practice syscall: %d\n", f->eax);
  } else if (args[0] == SYS_HALT) {
    printf("System call number: %d\n", args[0]);
    halt();
  } else if (args[0] == SYS_EXEC) {
    f->eax = exec((const char*)args[1]);
    printf("System call number: %d\n", args[0]);
  } else if (args[0] == SYS_WAIT) {
    f->eax = wait(args[1]);
    printf("System call number: %d\n", args[0]);
  } else if (args[0] == SYS_FORK) {
    f->eax = fork();
    printf("System call number: %d\n", args[0]);
  }
}
