
#include "devices/block.h"
#include "filesys/filesys.h"
#include "threads/synch.h"
#include "stdbool.h"

#define CACHE_SIZE 64  // Number of cache entries

struct cache_entry {
  block_sector_t sector;
  bool dirty;
  bool valid;
  bool clock_bit;
  bool loading;
  size_t access_count;
  struct lock entry_lock;
  struct condition ready;
  uint8_t data[BLOCK_SECTOR_SIZE];
};

void cache_init(void);
void cache_read(block_sector_t sector, void *buffer);
void cache_write(block_sector_t sector, const void *buffer);
void cache_flush(bool force);
void cache_shutdown(void);
void set_pending_write_back(bool value);
void cache_clear_sector(block_sector_t sector);