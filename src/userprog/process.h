#ifndef USERPROG_PROCESS_H
#define USERPROG_PROCESS_H

#include "threads/thread.h"
#include <stdint.h>

// At most 8MB can be allocated to the stack
// These defines will be used in Project 2: Multithreading
#define MAX_STACK_PAGES (1 << 11)
#define MAX_THREADS 127

/* PIDs and TIDs are the same type. PID should be
   the TID of the main thread of the process */
typedef tid_t pid_t;

/* Child process information for wait() */
struct child_info {
  pid_t pid;                  /* Process ID of the child */
  int exit_status;           /* Exit status of the child */
  bool waited;               /* Whether this child has been waited on */
  struct list_elem elem;     /* List element for children list */
};

/* Thread functions (Project 2: Multithreading) */
typedef void (*pthread_fun)(void*);
typedef void (*stub_fun)(pthread_fun, void*);

/* The process control block for a given process. Since
   there can be multiple threads per process, we need a separate
   PCB from the TCB. All TCBs in a process will have a pointer
   to the PCB, and the PCB will have a pointer to the main thread
   of the process, which is `special`. */
struct process {  
  /* Owned by process.c. */
  uint32_t* pagedir;          /* Page directory. */
  char process_name[16];      /* Name of the main thread */
  struct thread* main_thread; /* Pointer to main thread */
  struct file* fd_table[128]; /* File descriptor table */
  int fd_count;               /* Number of file descriptors */
  struct list children;       /* List of child threads */
  struct lock* child_lock;    /* Lock for child processes */
  struct list child_infos;    /* List of child process exit statuses */
  
  /* User space synchronization objects */
  struct lock user_locks[64]; /* Kernel locks for user space */
  bool lock_used[64];         /* Track which locks are in use */
  struct lock lock_table_lock;/* Protect the lock table */
};

void userprog_init(void);

pid_t process_execute(const char* file_name);
int process_wait(pid_t);
void process_exit(int status);
void process_activate(void);
pid_t process_fork(void);

bool is_main_thread(struct thread*, struct process*);
pid_t get_pid(struct process*);

tid_t pthread_execute(stub_fun, pthread_fun, void*);
tid_t pthread_join(tid_t);
void pthread_exit(void);
void pthread_exit_main(void);

int setup_fd(struct file*);
struct file* get_file(int);

#endif /* userprog/process.h */
