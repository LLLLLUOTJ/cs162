#ifndef USERPROG_PROCESS_H
#define USERPROG_PROCESS_H

#include "threads/thread.h"
#include "threads/synch.h"
#include <stdint.h>

// At most 8MB can be allocated to the stack
// These defines will be used in Project 2: Multithreading
#define MAX_STACK_PAGES (1 << 11)
#define MAX_THREADS 127
#define PROCESS_MAGIC 0xdeadbeef

/* PIDs and TIDs are the same type. PID should be
   the TID of the main thread of the process */
typedef tid_t pid_t;

/* Unified child information for wait() and join(). */
struct child_info {
  tid_t tid;                  /* TID of the child (process or thread). */
  struct list_elem elem;      /* List element for child_infos list. */
  int exit_status;            /* Exit status of the child. */
  struct semaphore wait_sema; /* Semaphore for parent to wait on. */
  struct semaphore join_sema; /* Semaphore for intra-process joiners. */
  struct lock join_lock;      /* Protects join_waited flag. */
  bool waited;                /* True if parent has already waited. */
  bool join_waited;           /* True if a thread has already joined. */
  bool is_process;            /* True if the child is a process, false for a thread. */
  bool is_forked_child;       /* True if the child was created by fork. */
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
  struct lock fd_lock;        /* Lock for file descriptor table. */
  struct file* exe_file;      /* Executable file kept open to deny writes */
  struct list child_infos;    /* List of child_info structs. */
  struct lock child_lock;     /* Lock for child_infos list. */
  bool is_cleaned_up;  /* True if process resources have been cleaned up */
  
  /* User space synchronization objects */
  struct lock user_locks[64]; /* Kernel locks for user space */
  bool lock_used[64];         /* Track which locks are in use */
  struct lock lock_table_lock;/* Protect the lock table */
  struct semaphore user_semas[64]; /* Kernel semaphores for user space */
  bool sema_used[64];              /* Track which semaphores are in use */
  struct lock sema_table_lock;     /* Protect the semaphore table */
  unsigned magic;             /* Magic number for detecting corruption. */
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
