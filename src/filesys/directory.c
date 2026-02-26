#include "filesys/directory.h"
#include <stdio.h>
#include <string.h>
#include <list.h>
#include "filesys/filesys.h"
#include "filesys/inode.h"
#include "threads/malloc.h"
#include "filesys/free-map.h"
#include "userprog/process.h"

/* A directory. */
struct dir {
  struct inode* inode; /* Backing store. */
  off_t pos;           /* Current position. */
};

/* A single directory entry. */
struct dir_entry {
  block_sector_t inode_sector; /* Sector number of header. */
  char name[NAME_MAX + 1];     /* Null terminated file name. */
  bool in_use;                 /* In use or free? */
};

off_t dir_get_pos(struct dir* dir) {
  return dir->pos;
}

/* Creates a directory with space for ENTRY_CNT entries in the
   given SECTOR.  Returns true if successful, false on failure. */
bool dir_create(block_sector_t sector, size_t entry_cnt) {
  return inode_create(sector, entry_cnt * sizeof(struct dir_entry), true);
}

/* Opens and returns the directory for the given INODE, of which
   it takes ownership.  Returns a null pointer on failure. */
struct dir* dir_open(struct inode* inode, int pos) {
  struct dir* dir = calloc(1, sizeof *dir);
  if (inode != NULL && dir != NULL) {
    dir->inode = inode;
    dir->pos = pos;
    return dir;
  } else {
    inode_close(inode);
    free(dir);
    return NULL;
  }
}

/* Opens the root directory and returns a directory for it.
   Return true if successful, false on failure. */
struct dir* dir_open_root(void) {
  return dir_open(inode_open(ROOT_DIR_SECTOR), 0);
}

/* Opens and returns a new directory for the same inode as DIR.
   Returns a null pointer on failure. */
struct dir* dir_reopen(struct dir* dir) {
  struct inode* inode = inode_reopen(dir->inode);
  if (inode_is_removed(inode)) {
    inode_close(inode);
    return NULL;
  }
  return dir_open(inode, dir->pos);
}

/* Destroys DIR and frees associated resources. */
void dir_close(struct dir* dir) {
  if (dir != NULL) {
    inode_close(dir->inode);
    free(dir);
  }
}

/* Returns the inode encapsulated by DIR. */
struct inode* dir_get_inode(struct dir* dir) {
  return dir->inode;
}

/* Searches DIR for a file with the given NAME.
   If successful, returns true, sets *EP to the directory entry
   if EP is non-null, and sets *OFSP to the byte offset of the
   directory entry if OFSP is non-null.
   otherwise, returns false and ignores EP and OFSP. */
static bool lookup(const struct dir* dir, const char* name, struct dir_entry* ep, off_t* ofsp) {
  struct dir_entry e;
  size_t ofs;

  ASSERT(dir != NULL);
  ASSERT(name != NULL);

  for (ofs = 0; inode_read_at(dir->inode, &e, sizeof e, ofs) == sizeof e; ofs += sizeof e)
    if (e.in_use && !strcmp(name, e.name)) {
      if (ep != NULL)
        *ep = e;
      if (ofsp != NULL)
        *ofsp = ofs;
      return true;
    }
  return false;
}

/* Searches DIR for a file with the given NAME
   and returns true if one exists, false otherwise.
   On success, sets *INODE to an inode for the file, otherwise to
   a null pointer.  The caller must close *INODE. */
bool dir_lookup(const struct dir* dir, const char* name, struct inode** inode) {
  struct dir_entry e;

  ASSERT(dir != NULL);
  ASSERT(name != NULL);

  if (lookup(dir, name, &e, NULL))
    *inode = inode_open(e.inode_sector);
  else
    *inode = NULL;

  return *inode != NULL;
}

/* Adds a file named NAME to DIR, which must not already contain a
   file by that name.  The file's inode is in sector
   INODE_SECTOR.
   Returns true if successful, false on failure.
   Fails if NAME is invalid (i.e. too long) or a disk or memory
   error occurs. */
bool dir_add(struct dir* dir, const char* name, block_sector_t inode_sector) {
  struct dir_entry e;
  off_t ofs;
  bool success = false;

  ASSERT(dir != NULL);
  ASSERT(name != NULL);

  /* Check NAME for validity. */
  if (*name == '\0' || strlen(name) > NAME_MAX)
    return false;

  /* Check that NAME is not in use. */
  if (lookup(dir, name, NULL, NULL))
    goto done;

  /* Set OFS to offset of free slot.
     If there are no free slots, then it will be set to the
     current end-of-file.

     inode_read_at() will only return a short read at end of file.
     Otherwise, we'd need to verify that we didn't get a short
     read due to something intermittent such as low memory. */
  for (ofs = 0; inode_read_at(dir->inode, &e, sizeof e, ofs) == sizeof e; ofs += sizeof e)
    if (!e.in_use)
      break;

  /* Write slot. */
  e.in_use = true;
  strlcpy(e.name, name, sizeof e.name);
  e.inode_sector = inode_sector;
  success = inode_write_at(dir->inode, &e, sizeof e, ofs, true) == sizeof e;

done:
  return success;
}

/* Removes any entry for NAME in DIR.
   Returns true if successful, false on failure,
   which occurs only if there is no file with the given NAME. */
bool dir_remove(struct dir* dir, const char* name) {
  struct dir_entry e;
  struct inode* inode = NULL;
  bool success = false;
  off_t ofs;

  ASSERT(dir != NULL);
  ASSERT(name != NULL);

  /* Find directory entry. */
  if (!lookup(dir, name, &e, &ofs))
    goto done;

  /* Open inode. */
  inode = inode_open(e.inode_sector);
  if (inode == NULL)
    goto done;

  /* Prevent deleting non-empty directories. */
  if (inode_is_dir(inode)) {
      struct dir *target = dir_open(inode_reopen(inode), 0);
      if (target) {
          struct dir_entry de;
          off_t off = 0;
          bool empty = true;
          while (inode_read_at(dir_get_inode(target), &de, sizeof de, off) == sizeof de) {
             off += sizeof de;
             if (de.in_use) {
                 if (strcmp(de.name, ".") != 0 && strcmp(de.name, "..") != 0) {
                     empty = false;
                     break;
                 }
             }
          }
          dir_close(target);
          if (!empty) goto done;
      }
  }

  /* Erase directory entry. */
  e.in_use = false;
  if (inode_write_at(dir->inode, &e, sizeof e, ofs, true) != sizeof e)
    goto done;

  /* Remove inode. */
  inode_remove(inode);
  success = true;

done:
  inode_close(inode);
  return success;
}

/* Reads the next directory entry in DIR and stores the name in
   NAME.  Returns true if successful, false if the directory
   contains no more entries. */
bool dir_readdir(struct dir* dir, char name[NAME_MAX + 1]) {
  struct dir_entry e;

  while (inode_read_at(dir->inode, &e, sizeof e, dir->pos) == sizeof e) {
    dir->pos += sizeof e;
    if (e.in_use) {
      if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
        continue;
      strlcpy(name, e.name, NAME_MAX + 1);
      return true;
    }
  }
  return false;
}


bool dir_chdir(struct dir* current_dir, const char* dir) {
  struct inode* inode = NULL;
  struct dir* new_dir = NULL;
  bool success = false;

  if (current_dir == NULL || dir == NULL)
    return false;

  if (strcmp(dir, "/") == 0) {
    new_dir = dir_open_root();
    if (new_dir != NULL) {
      struct process* pcb = thread_current()->pcb;
      if (pcb != NULL && pcb->cwd != NULL)
        dir_close(pcb->cwd);
      if (pcb != NULL)
        pcb->cwd = new_dir;
      success = true;
    }
    return success;
  }

  if (dir_lookup(current_dir, dir, &inode)) {
    if (inode != NULL && inode_is_dir(inode)) {
      new_dir = dir_open(inode, 0); /* takes ownership of inode on success */
      if (new_dir != NULL) {
        struct process* pcb = thread_current()->pcb;
        if (pcb != NULL && pcb->cwd != NULL)
          dir_close(pcb->cwd);
        if (pcb != NULL)
          pcb->cwd = new_dir;
        success = true;
        inode = NULL; /* consumed by dir_open */
      }
    }
  }

  if (inode != NULL)
    inode_close(inode);
  if (!success && new_dir != NULL)
    dir_close(new_dir);

  return success;
}

bool dir_create_dir(struct dir* current_dir, const char* dir) {
  block_sector_t sector = 0;
  bool success = false;

  if (current_dir == NULL || dir == NULL || *dir == '\0')
    return false;

  struct dir* new_dir = NULL;

  if (!free_map_allocate(1, &sector))
    return false;

  bool created = dir_create(sector, 16);
  if (created) {
    new_dir = dir_open(inode_open(sector), 0);
    if (new_dir != NULL &&
        dir_add(new_dir, ".", sector) &&
        dir_add(new_dir, "..", inode_get_inumber(current_dir->inode)) &&
        dir_add(current_dir, dir, sector)) {
      success = true;
    }
  }

  if (!success) {
    if (new_dir != NULL)
      dir_close(new_dir);
    if (created) {
      struct inode* ino = inode_open(sector);
      if (ino != NULL) {
        inode_remove(ino);
        inode_close(ino);
      }
    }
    free_map_release(sector, 1);
  } else {
    if (new_dir != NULL)
      dir_close(new_dir);
  }

  return success;
}