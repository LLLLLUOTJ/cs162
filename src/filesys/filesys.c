#include "filesys/filesys.h"
#include <debug.h>
#include <stdio.h>
#include <string.h>
#include "filesys/file.h"
#include "filesys/free-map.h"
#include "filesys/inode.h"
#include "filesys/directory.h"
#include "filesys/cache.h"
#include <stdbool.h>
#include "threads/synch.h"
#include "threads/thread.h"
#include "userprog/process.h"

/* Partition that contains the file system. */
struct block* fs_device;

struct rw_lock filesys_lock;

static void do_format(void);

/* Initializes the file system module.
   If FORMAT is true, reformats the file system. */
void filesys_init(bool format) {
  fs_device = block_get_role(BLOCK_FILESYS);
  if (fs_device == NULL)
    PANIC("No file system device found, can't initialize file system.");

  inode_init();
  free_map_init();

  if (format)
    do_format();

  free_map_open();
  rw_lock_init(&filesys_lock);
}

/* Shuts down the file system module, writing any unwritten data
   to disk. */
void filesys_done(void) { 
  cache_shutdown();
  free_map_close(); 
}

/* Resolves the path to the directory containing the file, and the file name itself.
   Returns the directory, and stores the filename in file_name. 
   Caller is responsible for closing the returned directory. */
static struct dir* resolve_path(const char* path, char* file_name) {
  struct dir* dir;
  
  if (path == NULL || file_name == NULL) return NULL;
  
  if (path[0] == '/') {
      dir = dir_open_root();
  } else {
      struct process* pcb = thread_current()->pcb;
      if (pcb && pcb->cwd) {
          dir = dir_reopen(pcb->cwd);
      } else {
          dir = dir_open_root();
      }
  }
  
  if (dir == NULL) return NULL;
  
  /* Copy path to mutable buffer. */
  char *path_copy = malloc(strlen(path) + 1);
  if (!path_copy) {
      dir_close(dir);
      return NULL;
  }
  memcpy(path_copy, path, strlen(path) + 1);
  
  char *save_ptr, *next_token;
  char *token = strtok_r(path_copy, "/", &save_ptr);
  next_token = strtok_r(NULL, "/", &save_ptr);
  
  if (token == NULL) {
      /* Path was "/" or empty. Return current dir ("." implicit) */
      strlcpy(file_name, ".", NAME_MAX + 1);
      free(path_copy);
      return dir;
  }
  
  while (next_token != NULL) {
      struct inode *inode = NULL;
      if (!dir_lookup(dir, token, &inode)) {
          dir_close(dir);
          free(path_copy);
          return NULL;
      }
      
      if (!inode_is_dir(inode)) {
          inode_close(inode);
          dir_close(dir);
          free(path_copy);
          return NULL;
      }
      
      dir_close(dir);
      dir = dir_open(inode, 0);
      if (dir == NULL) {
          free(path_copy);
          return NULL;
      }
      
      token = next_token;
      next_token = strtok_r(NULL, "/", &save_ptr);
  }
  if (strlen(token) > NAME_MAX) {
      dir_close(dir);
      free(path_copy);
      return NULL;
  }
  strlcpy(file_name, token, NAME_MAX + 1);
  free(path_copy);
  return dir;
}

/* Creates a file named NAME with the given INITIAL_SIZE.
   Returns true if successful, false otherwise.
   Fails if a file named NAME already exists,
   or if internal memory allocation fails. */
bool filesys_create(const char* name, off_t initial_size) {
  
  rw_lock_acquire(&filesys_lock, RW_WRITER);
  
  char file_name[NAME_MAX + 1];
  struct dir* dir = resolve_path(name, file_name);
  block_sector_t inode_sector = 0;
  
  bool success = (dir != NULL && free_map_allocate(1, &inode_sector) &&
                  inode_create(inode_sector, initial_size, false) && dir_add(dir, file_name, inode_sector));
  if (!success && inode_sector != 0)
    free_map_release(inode_sector, 1);
  
  if (dir != NULL) dir_close(dir);
  
  rw_lock_release(&filesys_lock, RW_WRITER);

  return success;
}

/* Opens the file with the given NAME.
   Returns the new file if successful or a null pointer
   otherwise.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
struct file* filesys_open(const char* name, bool executable) {
  rw_lock_acquire(&filesys_lock, RW_WRITER);
  
  char file_name[NAME_MAX + 1];
  struct dir* dir = resolve_path(name, file_name);
  struct inode* inode = NULL;

  if (dir != NULL) {
    dir_lookup(dir, file_name, &inode);
  }
  dir_close(dir);
    
  rw_lock_release(&filesys_lock, RW_WRITER);
  if (inode == NULL)
    return NULL;

  return file_open(inode, executable);
}

/* Deletes the file named NAME.
   Returns true if successful, false on failure.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
bool filesys_remove(const char* name) {
  rw_lock_acquire(&filesys_lock, RW_WRITER);
  
  char file_name[NAME_MAX + 1];
  struct dir* dir = resolve_path(name, file_name);
  
  bool success = dir != NULL && dir_remove(dir, file_name);
  if (dir != NULL) dir_close(dir);
  
  rw_lock_release(&filesys_lock, RW_WRITER);

  return success;
}

/* Formats the file system. */
static void do_format(void) {
  printf("Formatting file system...");
  free_map_create();
  if (!dir_create(ROOT_DIR_SECTOR, 16))
    PANIC("root directory creation failed");
  struct dir *root = dir_open(inode_open(ROOT_DIR_SECTOR), 0);
  dir_add(root, ".", ROOT_DIR_SECTOR);
  dir_add(root, "..", ROOT_DIR_SECTOR);
  dir_close(root);
  free_map_close();
  
  printf("done.\n");
}

/* Changes the current working directory of the 
   process to dir, which may be relative or absolute. 
   Returns true if successful, false on failure. */
bool filesys_chdir(const char* name) {
  rw_lock_acquire(&filesys_lock, RW_WRITER);
  
  char file_name[NAME_MAX + 1];
  struct dir* dir = resolve_path(name, file_name);
  bool success = false;
  
  if (dir != NULL) {
      struct inode *inode = NULL;
      if (strcmp(file_name, ".") == 0) {
          inode = inode_reopen(dir_get_inode(dir));
      } else {
          dir_lookup(dir, file_name, &inode);
      }
      
      if (inode != NULL) {
          // Ensure it is a directory
          if (inode_is_dir(inode)) {
              struct dir *next_dir = dir_open(inode, 0);
              if (next_dir != NULL) {
                   struct process* pcb = thread_current()->pcb;
                   if (pcb) {
                       if (pcb->cwd) dir_close(pcb->cwd);
                       pcb->cwd = next_dir;
                       success = true;
                   } else {
                       dir_close(next_dir);
                   }
              }
          } else {
              inode_close(inode);
          }
      }
      dir_close(dir);
  }

  rw_lock_release(&filesys_lock, RW_WRITER);
  return success;
}

/* Creates a directory named dir, which may be relative or absolute.
   Returns true if successful, false on failure. */
bool filesys_create_dir(const char* name) {
  rw_lock_acquire(&filesys_lock, RW_WRITER);
  
  char file_name[NAME_MAX + 1];
  struct dir* dir = resolve_path(name, file_name);
  block_sector_t inode_sector = 0;
  bool success = false;
  
  if (dir != NULL) {
      if (free_map_allocate(1, &inode_sector)) {
           if (dir_create(inode_sector, 16)) {
               if (dir_add(dir, file_name, inode_sector)) {
                   struct dir *new_dir = dir_open(inode_open(inode_sector), 0);
                   if (new_dir) {
                       dir_add(new_dir, ".", inode_sector);
                       dir_add(new_dir, "..", inode_get_inumber(dir_get_inode(dir)));
                       dir_close(new_dir);
                       success = true;
                   }
               }
           }
           if (!success) free_map_release(inode_sector, 1);
      }
      dir_close(dir);
  }
  
  rw_lock_release(&filesys_lock, RW_WRITER);
  return success;
}

/* Reads a directory entry from DIR and stores the name in NAME.
   Returns true if successful, false if the directory contains
   no more entries. */
bool filesys_readdir(struct file* dir_file, char* name) {
  rw_lock_acquire(&filesys_lock, RW_READER);
  if (dir_file == NULL || !filesys_isdir(dir_file)) {
    rw_lock_release(&filesys_lock, RW_READER);
    return false;
  }
  struct dir* dir = file_get_dir(dir_file);
  if (dir == NULL) {
    dir = dir_open(file_get_inode(dir_file), file_tell(dir_file));
    file_insert_dir(dir_file, dir);
  }
  bool success = false;
  if (dir != NULL) {
    success = dir_readdir(dir, name);
  }
  if (success) {
    file_seek(dir_file, dir_get_pos(dir));
  }
  rw_lock_release(&filesys_lock, RW_READER);
  return success;
}

/* Returns true if FILE is a directory, false if it is a regular file. */
bool filesys_isdir(struct file* file) {
  rw_lock_acquire(&filesys_lock, RW_READER);
  struct inode* inode = file_get_inode(file);
  bool result = inode_is_dir(inode);
  rw_lock_release(&filesys_lock, RW_READER);
  return result;
}

/* Returns the inode number of FILE. */
int filesys_inumber(struct file* file) {
  rw_lock_acquire(&filesys_lock, RW_READER);
  struct inode* inode = file_get_inode(file);
  int inumber = (int)inode_get_inumber(inode);
  rw_lock_release(&filesys_lock, RW_READER);
  return inumber;
}