#include "filesys/inode.h"
#include <list.h>
#include <debug.h>
#include <round.h>
#include <string.h>
#include "filesys/filesys.h"
#include "filesys/free-map.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include "filesys/cache.h"
#include <stdio.h>
#include "threads/thread.h"

/* Identifies an inode. */
#define INODE_MAGIC 0x494e4f44

/* On-disk inode.
   Must be exactly BLOCK_SECTOR_SIZE bytes long. */
#define DIRECT_BLOCKS_COUNT 123
#define INDIRECT_BLOCK_PTRS 128 // 512 / 4

struct inode_disk {
  off_t length;                       /* File size in bytes. */
  unsigned magic;                     /* Magic number. */
  uint32_t is_dir;                    /* True if directory, false if file. */
  block_sector_t direct[DIRECT_BLOCKS_COUNT];
  block_sector_t indirect;
  block_sector_t doubly_indirect;
};

struct index_block {
    block_sector_t blocks[INDIRECT_BLOCK_PTRS];
};

/* Returns the number of sectors to allocate for an inode SIZE
   bytes long. */
static inline size_t bytes_to_sectors(off_t size) { return DIV_ROUND_UP(size, BLOCK_SECTOR_SIZE); }

/* In-memory inode. */
struct inode {
  struct list_elem elem;  /* Element in inode list. */
  block_sector_t sector;  /* Sector number of disk location. */
  int open_cnt;           /* Number of openers. */
  bool removed;           /* True if deleted, false otherwise. */
  int deny_write_cnt;     /* 0: writes ok, >0: deny writes. */
  struct inode_disk data; /* Inode content. */
  struct rw_lock lock;    /* Lock for synchronizing access. */
  bool is_dir;            /* True if directory, false if file. */
};

/* Returns the block device sector that contains byte offset POS
   within INODE.
   Returns -1 if INODE does not contain data for a byte at offset
   POS. */
static block_sector_t byte_to_sector(const struct inode* inode, off_t pos) {
  ASSERT(inode != NULL);
  if (pos < inode->data.length) {
    off_t index = pos / BLOCK_SECTOR_SIZE;
    block_sector_t ret = 0;

    if (index < DIRECT_BLOCKS_COUNT) {
        ret = inode->data.direct[index];
    } else {
        index -= DIRECT_BLOCKS_COUNT;
        
        if (index < INDIRECT_BLOCK_PTRS) {
            if (inode->data.indirect != 0) {
                struct index_block *indirect = calloc(1, sizeof(struct index_block));
                if (indirect) {
                    cache_read(inode->data.indirect, indirect);
                    ret = indirect->blocks[index];
                    free(indirect);
                }
            }
        } else {
            index -= INDIRECT_BLOCK_PTRS;
            if (inode->data.doubly_indirect != 0) {
                off_t l1 = index / INDIRECT_BLOCK_PTRS;
                off_t l2 = index % INDIRECT_BLOCK_PTRS;
                struct index_block *d_indirect = calloc(1, sizeof(struct index_block));
                
                if (d_indirect) {
                    cache_read(inode->data.doubly_indirect, d_indirect);
                    block_sector_t indirect_sector = d_indirect->blocks[l1];
                    free(d_indirect);
                    
                    if (indirect_sector != 0) {
                         struct index_block *indirect = calloc(1, sizeof(struct index_block));
                         if (indirect) {
                             cache_read(indirect_sector, indirect);
                             ret = indirect->blocks[l2];
                             free(indirect); 
                         }
                    }
                }
            }
        }
    }
    return ret;
  }
  else {
    return -1;
  }
}

/* List of open inodes, so that opening a single inode twice
   returns the same `struct inode'. */
static struct list open_inodes;

struct rw_lock open_inodes_lock;

/* Initializes the inode module. */
void inode_init(void) { 
  list_init(&open_inodes); 
  rw_lock_init(&open_inodes_lock);
}

/* Initializes an inode with LENGTH bytes of data and
   writes the new inode to sector SECTOR on the file system
   device.
   Returns true if successful.
   Returns false if memory or disk allocation fails. */
bool inode_create(block_sector_t sector, off_t length, bool is_dir) {
  struct inode_disk* disk_inode = NULL;
  bool success = false;

  ASSERT(length >= 0);

  /* If this assertion fails, the inode structure is not exactly
     one sector in size, and you should fix that. */
  ASSERT(sizeof *disk_inode == BLOCK_SECTOR_SIZE);

  disk_inode = calloc(1, sizeof *disk_inode);
  if (disk_inode != NULL) {
    disk_inode->length = length;
    disk_inode->magic = INODE_MAGIC;
    disk_inode->is_dir = is_dir ? 1 : 0;
    
    /* Optimized: Don't allocate data sectors here (sparse). 
       Data sectors will be allocated on write. */
    
    /* Note: We should use cache_write, but since this is a new sector 
       allocated by free_map (likely in caller), we can just write it.
       Using block_write is safe if cache is unaware, but better to use cache_write
       if we initialized cache. 
       Actually, let's use cache_write to prime the cache. */
    cache_write(sector, disk_inode);
    success = true;
    free(disk_inode);
  }
  return success;
}

/* Reads an inode from SECTOR
   and returns a `struct inode' that contains it.
   Returns a null pointer if memory allocation fails. */
struct inode* inode_open(block_sector_t sector) {
  struct list_elem* e;
  struct inode* inode;

  /* Check whether this inode is already open. */
  rw_lock_acquire(&open_inodes_lock, RW_READER);
  for (e = list_begin(&open_inodes); e != list_end(&open_inodes); e = list_next(e)) {
    inode = list_entry(e, struct inode, elem);
    if (inode->sector == sector) {
      rw_lock_release(&open_inodes_lock, RW_READER);
      inode_reopen(inode);
      return inode;
    }
  }
  rw_lock_release(&open_inodes_lock, RW_READER);

  /* If not in open_inodes, allocate memory and read from disk. */
  inode = malloc(sizeof *inode);
  if (inode == NULL) {
    return NULL;
  }

  /* Initialize before adding to the list to avoid race conditions. */
  inode->sector = sector;
  inode->open_cnt = 1;
  inode->deny_write_cnt = 0;
  inode->removed = false;
  rw_lock_init(&inode->lock);
  cache_read(inode->sector, &inode->data);
  inode->is_dir = inode->data.is_dir;

  /* Now, acquire writer lock to add the fully initialized inode to the list. */
  rw_lock_acquire(&open_inodes_lock, RW_WRITER);
  /* Re-check if another thread opened it in the meantime. */
  struct inode* existing_inode = NULL;
  for (e = list_begin(&open_inodes); e != list_end(&open_inodes); e = list_next(e)) {
      struct inode* i = list_entry(e, struct inode, elem);
      if (i->sector == sector) {
          existing_inode = i;
          break;
      }
  }

  if (existing_inode) {
      /* Another thread opened it. Use the existing one. */
      rw_lock_release(&open_inodes_lock, RW_WRITER);
      free(inode); // Free the one we allocated.
      inode_reopen(existing_inode);
      return existing_inode;
  } else {
      /* Add the new, fully initialized inode to the list. */
      list_push_front(&open_inodes, &inode->elem);
      rw_lock_release(&open_inodes_lock, RW_WRITER);
      return inode;
  }
}

/* Reopens and returns INODE. */
struct inode* inode_reopen(struct inode* inode) {
  if (inode != NULL) {
    inode->open_cnt++;
  }
  return inode;
}

/* Returns INODE's inode number. */
block_sector_t inode_get_inumber(const struct inode* inode) { 
  return inode->sector; 
}

/* Helper to free all blocks referenced by inode */
static void inode_free_data(struct inode *inode) {
    int i, j;
    // Direct
    for (i = 0; i < DIRECT_BLOCKS_COUNT; i++) {
        if (inode->data.direct[i] != 0) free_map_release(inode->data.direct[i], 1);
    }
    // Indirect
    if (inode->data.indirect != 0) {
        struct index_block block;
        cache_read(inode->data.indirect, &block);
        for (i = 0; i < INDIRECT_BLOCK_PTRS; i++) {
            if (block.blocks[i] != 0) free_map_release(block.blocks[i], 1);
        }
        free_map_release(inode->data.indirect, 1);
    }
    // Doubly Indirect
    if (inode->data.doubly_indirect != 0) {
        struct index_block block1;
        cache_read(inode->data.doubly_indirect, &block1);
        for (i = 0; i < INDIRECT_BLOCK_PTRS; i++) {
            if (block1.blocks[i] != 0) {
                struct index_block block2;
                cache_read(block1.blocks[i], &block2);
                for (j = 0; j < INDIRECT_BLOCK_PTRS; j++) {
                    if (block2.blocks[j] != 0) free_map_release(block2.blocks[j], 1);
                }
                free_map_release(block1.blocks[i], 1);
            }
        }
        free_map_release(inode->data.doubly_indirect, 1);
    }
}

/* Closes INODE and writes it to disk.
   If this was the last reference to INODE, frees its memory.
   If INODE was also a removed inode, frees its blocks. */
void inode_close(struct inode* inode) {
  /* Ignore null pointer. */
  if (inode == NULL)
    return;

  rw_lock_acquire(&inode->lock, RW_WRITER);
  /* Release resources if this was the last opener. */
  if (--inode->open_cnt <= 0) {
    /* Remove from inode list. */
    rw_lock_acquire(&open_inodes_lock, RW_WRITER);
    list_remove(&inode->elem);
    rw_lock_release(&open_inodes_lock, RW_WRITER);

    /* Deallocate blocks if removed. */
    if (inode->removed) {
      inode_free_data(inode);
      free_map_release(inode->sector, 1);
    } else {
      /* Write back inode data to disk before freeing memory. */
      cache_write(inode->sector, &inode->data);
    }
    
    free(inode);
    return;
  }
  rw_lock_release(&inode->lock, RW_WRITER);
}

/* Marks INODE to be deleted when it is closed by the last caller who
   has it open. */
void inode_remove(struct inode* inode) {
  ASSERT(inode != NULL);
  rw_lock_acquire(&inode->lock, RW_WRITER);
  inode->removed = true;
  rw_lock_release(&inode->lock, RW_WRITER);
}

/* Reads SIZE bytes from INODE into BUFFER, starting at position OFFSET.
   Returns the number of bytes actually read, which may be less
   than SIZE if an error occurs or end of file is reached. */
off_t inode_read_at(struct inode* inode, void* buffer_, off_t size, off_t offset) {
  uint8_t* buffer = buffer_;
  off_t bytes_read = 0;
  uint8_t* bounce = NULL;
  rw_lock_acquire(&inode->lock, RW_READER);
  while (size > 0) {
    /* Disk sector to read, starting byte offset within sector. */
    block_sector_t sector_idx = byte_to_sector(inode, offset);
    int sector_ofs = offset % BLOCK_SECTOR_SIZE;

    /* Bytes left in inode, bytes left in sector, lesser of the two. */
    off_t inode_left = inode_length(inode) - offset;
    int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
    int min_left = inode_left < sector_left ? inode_left : sector_left;

    /* Number of bytes to actually copy out of this sector. */
    int chunk_size = size < min_left ? size : min_left;
    if (chunk_size <= 0)
      break;

    if (sector_idx == 0) {
      memset(buffer + bytes_read, 0, chunk_size);
    } else if (sector_ofs == 0 && chunk_size == BLOCK_SECTOR_SIZE) {
      /* Read full sector directly into caller's buffer. */
      cache_read(sector_idx, buffer + bytes_read);
    } else {
      /* Read sector into bounce buffer, then partially copy
             into caller's buffer. */
      if (bounce == NULL) {
        bounce = malloc(BLOCK_SECTOR_SIZE);
        if (bounce == NULL)
          break;
      }
      cache_read(sector_idx, bounce);
      memcpy(buffer + bytes_read, bounce + sector_ofs, chunk_size);
    }

    /* Advance. */
    size -= chunk_size;
    offset += chunk_size;
    bytes_read += chunk_size;
  }
  free(bounce);
  rw_lock_release(&inode->lock, RW_READER);

  return bytes_read;
}

/* Helper to allocate sector */
static bool inode_allocate(struct inode *inode, off_t pos, block_sector_t *sector_ptr) {
  off_t index = pos / BLOCK_SECTOR_SIZE; // Logical block index within the file
  static char zeros[BLOCK_SECTOR_SIZE]; // avoid large stack allocation
  memset(zeros, 0, BLOCK_SECTOR_SIZE);

    if (index < DIRECT_BLOCKS_COUNT) {
        if (inode->data.direct[index] == 0) {
            if (!free_map_allocate(1, &inode->data.direct[index])) return false;
            cache_write(inode->data.direct[index], zeros);
            cache_write(inode->sector, &inode->data);
        }
        *sector_ptr = inode->data.direct[index];
        return true;
    }
    index -= DIRECT_BLOCKS_COUNT;
    
    if (index < INDIRECT_BLOCK_PTRS) {
        if (inode->data.indirect == 0) {
            if (!free_map_allocate(1, &inode->data.indirect)) return false;
            cache_write(inode->sector, &inode->data);
            cache_write(inode->data.indirect, zeros);
        }
        
        struct index_block block;
        cache_read(inode->data.indirect, &block);
        if (block.blocks[index] == 0) {
             if (!free_map_allocate(1, &block.blocks[index])) return false;
             cache_write(block.blocks[index], zeros);
             cache_write(inode->data.indirect, &block);
        }
        *sector_ptr = block.blocks[index];
        return true;
    }
    index -= INDIRECT_BLOCK_PTRS;
    
    if (index < INDIRECT_BLOCK_PTRS * INDIRECT_BLOCK_PTRS) {
        off_t l1 = index / INDIRECT_BLOCK_PTRS;
        off_t l2 = index % INDIRECT_BLOCK_PTRS;
        
        if (inode->data.doubly_indirect == 0) {
            if (!free_map_allocate(1, &inode->data.doubly_indirect)) return false;
            cache_write(inode->sector, &inode->data);
            cache_write(inode->data.doubly_indirect, zeros);
        }
        
        struct index_block block1;
        cache_read(inode->data.doubly_indirect, &block1);
        if (block1.blocks[l1] == 0) {
             if (!free_map_allocate(1, &block1.blocks[l1])) return false;
             cache_write(block1.blocks[l1], zeros);
             cache_write(inode->data.doubly_indirect, &block1);
        }
        
        struct index_block block2;
        cache_read(block1.blocks[l1], &block2);
        if (block2.blocks[l2] == 0) {
             if (!free_map_allocate(1, &block2.blocks[l2])) return false;
             cache_write(block2.blocks[l2], zeros);
             cache_write(block1.blocks[l1], &block2);
        }
        *sector_ptr = block2.blocks[l2];
        return true;
    }
    return false;
}

/* Writes SIZE bytes from BUFFER into INODE, starting at OFFSET.
   Returns the number of bytes actually written, which may be
   less than SIZE if end of file is reached or an error occurs.
   (Normally a write at end of file would extend the inode, but
   growth is not yet implemented.) */
off_t inode_write_at(struct inode* inode, const void* buffer_, off_t size, off_t offset, bool is_dir) {
  const uint8_t* buffer = buffer_;
  off_t bytes_written = 0;
  uint8_t* bounce = NULL;
  ASSERT(inode != NULL);
  
  rw_lock_acquire(&inode->lock, RW_WRITER);
  
  if (!is_dir && inode->deny_write_cnt > 0) {
    rw_lock_release(&inode->lock, RW_WRITER);
    return 0;
  }
  
  // Extend file if needed
  if (offset + size > inode->data.length) {
      inode->data.length = offset + size;
      cache_write(inode->sector, &inode->data); // Write back inode to disk
  }

  while (size > 0) {
    /* Sector to write, starting byte offset within sector. */
    block_sector_t sector_idx;
    if (!inode_allocate(inode, offset, &sector_idx)) break; 

    int sector_ofs = offset % BLOCK_SECTOR_SIZE;

    /* Bytes left in inode, bytes left in sector, lesser of the two. */
    off_t inode_left = inode_length(inode) - offset;
    int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
    int min_left = inode_left < sector_left ? inode_left : sector_left;

    /* Number of bytes to actually write into this sector. */
    int chunk_size = size < min_left ? size : min_left;
    if (chunk_size <= 0)
      break;

    if (sector_ofs == 0 && chunk_size == BLOCK_SECTOR_SIZE) {
      /* Write full sector directly to disk. */
      cache_write(sector_idx, buffer + bytes_written);
    } else {
      /* We need a bounce buffer. */
      if (bounce == NULL) {
        bounce = malloc(BLOCK_SECTOR_SIZE);
        if (bounce == NULL)
          break;
      }

      /* If the sector contains data before or after the chunk
             we're writing, then we need to read in the sector
             first.  Otherwise we start with a sector of all zeros. */
      if (sector_ofs > 0 || chunk_size < sector_left)
        cache_read(sector_idx, bounce);
      else
        memset(bounce, 0, BLOCK_SECTOR_SIZE);
      memcpy(bounce + sector_ofs, buffer + bytes_written, chunk_size);
      cache_write(sector_idx, bounce);
    }

    /* Advance. */
    size -= chunk_size;
    offset += chunk_size;
    bytes_written += chunk_size;
  }
  free(bounce);
  rw_lock_release(&inode->lock, RW_WRITER);

  return bytes_written;
}

/* Disables writes to INODE.
   May be called at most once per inode opener. */
void inode_deny_write(struct inode* inode) {
  ASSERT(inode != NULL);
  rw_lock_acquire(&inode->lock, RW_WRITER);
  inode->deny_write_cnt++;
  ASSERT(inode->deny_write_cnt <= inode->open_cnt);
  rw_lock_release(&inode->lock, RW_WRITER);
}

/* Re-enables writes to INODE.
   Must be called once by each inode opener who has called
   inode_deny_write() on the inode, before closing the inode. */
void inode_allow_write(struct inode* inode) {
  ASSERT(inode != NULL);
  rw_lock_acquire(&inode->lock, RW_WRITER);
  ASSERT(inode->deny_write_cnt > 0);
  ASSERT(inode->deny_write_cnt <= inode->open_cnt);
  inode->deny_write_cnt--;
  rw_lock_release(&inode->lock, RW_WRITER);
}

bool inode_is_deny(struct inode* inode) {
  ASSERT(inode != NULL);
  rw_lock_acquire(&inode->lock, RW_READER);
  if (inode->deny_write_cnt > 0) {
    rw_lock_release(&inode->lock, RW_READER);
    return true;
  }
  rw_lock_release(&inode->lock, RW_READER);
  return false;
}

/* Returns the length, in bytes, of INODE's data. */
off_t inode_length(const struct inode* inode) { 
  return inode->data.length; 
}

bool inode_is_dir(struct inode* inode) {
  ASSERT(inode != NULL);
  rw_lock_acquire(&inode->lock, RW_READER);
  bool is_dir = false;
  if (inode->data.magic == INODE_MAGIC) {
    is_dir = inode->is_dir;
  }
  rw_lock_release(&inode->lock, RW_READER);
  return is_dir;
}

bool inode_is_removed(struct inode* inode) {
  if (inode == NULL) return true;
  rw_lock_acquire(&inode->lock, RW_READER);
  bool is_removed = false;
  if (inode->data.magic == INODE_MAGIC) {
    is_removed = inode->removed;
  }
  rw_lock_release(&inode->lock, RW_READER);
  return is_removed;
}