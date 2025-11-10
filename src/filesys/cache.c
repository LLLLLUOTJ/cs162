#include "filesys/cache.h"
#include "devices/block.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include <stdbool.h>
#include <string.h>

bool pending_write_back = false;

static struct lock cache_lock;
static struct cache_entry cache_entries[CACHE_SIZE];
static size_t clock_hand;

static struct cache_entry *lookup_entry(block_sector_t sector);
static struct cache_entry *fetch_entry(block_sector_t sector);
static struct cache_entry *get_free_entry(void);
static struct cache_entry *evict_entry(void);
static void write_back(struct cache_entry *entry);

void cache_init(void) {
  lock_init(&cache_lock);
  clock_hand = 0;
  for (size_t i = 0; i < CACHE_SIZE; i++) {
    struct cache_entry *entry = &cache_entries[i];
    entry->sector = (block_sector_t)-1;
    entry->dirty = false;
    entry->valid = false;
    entry->clock_bit = false;
    entry->access_count = 0;
    memset(entry->data, 0, BLOCK_SECTOR_SIZE);
  }
}

void cache_read(block_sector_t sector, void *buffer) {
  if (pending_write_back) cache_flush(false);
  lock_acquire(&cache_lock);
  struct cache_entry *entry = fetch_entry(sector);
  memcpy(buffer, entry->data, BLOCK_SECTOR_SIZE);
  entry->access_count++;
  entry->clock_bit = true;
  lock_release(&cache_lock);
}

void cache_write(block_sector_t sector, const void *buffer) {
  if (pending_write_back) cache_flush(false);
  lock_acquire(&cache_lock);
  struct cache_entry *entry = fetch_entry(sector);
  memcpy(entry->data, buffer, BLOCK_SECTOR_SIZE);
  entry->dirty = true;
  entry->access_count++;
  entry->clock_bit = true;
  lock_release(&cache_lock);
}

void cache_flush(bool force) {
  lock_acquire(&cache_lock);
  for (size_t i = 0; i < CACHE_SIZE; i++) {
    struct cache_entry *entry = &cache_entries[i];
    if ((entry->dirty && entry->access_count > 0) || force) {
      write_back(entry);
    }
    entry->access_count = 0;
  }
  lock_release(&cache_lock);
  set_pending_write_back(false);
}

void cache_shutdown(void) { cache_flush(true); }

static struct cache_entry *lookup_entry(block_sector_t sector) {
  for (size_t i = 0; i < CACHE_SIZE; i++) {
    struct cache_entry *entry = &cache_entries[i];
    if (entry->valid && entry->sector == sector)
      return entry;
  }
  return NULL;
}

static struct cache_entry *fetch_entry(block_sector_t sector) {
  struct cache_entry *entry = lookup_entry(sector);
  if (entry != NULL)
    return entry;

  struct cache_entry *target = get_free_entry();

  /* Release global lock while performing I/O to avoid blocking others. */
  lock_release(&cache_lock);
  block_read(fs_device, sector, target->data);
  lock_acquire(&cache_lock);

  /* Another thread may have inserted the same sector while we were unlocked. */
  entry = lookup_entry(sector);
  if (entry != NULL) {
    return entry;
  }

  target->sector = sector;
  target->dirty = false;
  target->valid = true;
  target->clock_bit = true;
  target->access_count = 0;
  return target;
}

static struct cache_entry *get_free_entry(void) {
  for (size_t i = 0; i < CACHE_SIZE; i++) {
    struct cache_entry *entry = &cache_entries[i];
    if (!entry->valid)
      return entry;
  }
  return evict_entry();
}

static struct cache_entry *evict_entry(void) {
  while (true) {
    struct cache_entry *entry = &cache_entries[clock_hand];
    clock_hand = (clock_hand + 1) % CACHE_SIZE;

    if (!entry->valid)
      return entry;

    if (entry->clock_bit) {
      entry->clock_bit = false;
      continue;
    }

    write_back(entry);
    entry->valid = false;
    entry->dirty = false;
    entry->sector = (block_sector_t)-1;
    entry->access_count = 0;
    memset(entry->data, 0, BLOCK_SECTOR_SIZE);
    return entry;
  }
}

static void write_back(struct cache_entry *entry) {
  if (entry->valid && entry->dirty && entry->sector != (block_sector_t)-1)
    block_write(fs_device, entry->sector, entry->data);
  entry->dirty = false;
}

static void clear_entry(struct cache_entry *entry) {
  if (entry == NULL) return;
  entry->valid = false;
  entry->dirty = false;
  entry->sector = (block_sector_t)-1;
  entry->clock_bit = false;
  entry->access_count = 0;
  memset(entry->data, 0, BLOCK_SECTOR_SIZE);
}

void cache_clear_sector(block_sector_t sector) {
  lock_acquire(&cache_lock);
  struct cache_entry *entry = lookup_entry(sector);
  if (entry != NULL) {
    write_back(entry);
    // clear_entry(entry);
  }
  lock_release(&cache_lock);
}

void set_pending_write_back(bool value) {
  pending_write_back = value;
}