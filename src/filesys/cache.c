#include "filesys/cache.h"
#include "devices/block.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include <stdbool.h>
#include <string.h>
#include <stdio.h>

bool pending_write_back = false;

static struct lock cache_lock;
static struct cache_entry cache_entries[CACHE_SIZE];
static size_t clock_hand;

static struct cache_entry *lookup_entry(block_sector_t sector);
static struct cache_entry *fetch_entry(block_sector_t sector);
static struct cache_entry *get_free_entry(void);
static struct cache_entry *evict_entry(void);
static void write_back(struct cache_entry *entry);
static void await_ready(struct cache_entry *entry);
static struct cache_entry *prepare_entry(block_sector_t sector);

void cache_init(void) {
  lock_init(&cache_lock);
  clock_hand = 0;
  for (size_t i = 0; i < CACHE_SIZE; i++) {
    struct cache_entry *entry = &cache_entries[i];
    entry->sector = (block_sector_t)-1;
    entry->dirty = false;
    entry->valid = false;
    entry->clock_bit = false;
    entry->loading = false;
    entry->access_count = 0;
    lock_init(&entry->entry_lock);
    cond_init(&entry->ready);
    memset(entry->data, 0, BLOCK_SECTOR_SIZE);
  }
}

void cache_read(block_sector_t sector, void *buffer) {
  if (pending_write_back)
    cache_flush(false);

  struct cache_entry *entry = fetch_entry(sector);
  memcpy(buffer, entry->data, BLOCK_SECTOR_SIZE);

  lock_acquire(&cache_lock);
  entry->access_count++;
  entry->clock_bit = true;
  lock_release(&cache_lock);

  lock_release(&entry->entry_lock);
}

void cache_write(block_sector_t sector, const void *buffer) {
  if (pending_write_back)
    cache_flush(false);

  struct cache_entry *entry = fetch_entry(sector);
  memcpy(entry->data, buffer, BLOCK_SECTOR_SIZE);
  entry->dirty = true;

  lock_acquire(&cache_lock);
  entry->access_count++;
  entry->clock_bit = true;
  lock_release(&cache_lock);

  lock_release(&entry->entry_lock);
}

void cache_flush(bool force) {
  for (size_t i = 0; i < CACHE_SIZE; i++) {
    lock_acquire(&cache_lock);
    struct cache_entry *entry = &cache_entries[i];
    bool do_write = (entry->dirty && entry->access_count > 0) || force;
    entry->access_count = 0;
    lock_release(&cache_lock);

    if (do_write) {
      lock_acquire(&entry->entry_lock);
      await_ready(entry);
      write_back(entry);
      lock_release(&entry->entry_lock);
    }
  }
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
  lock_acquire(&cache_lock);
  struct cache_entry *entry = lookup_entry(sector);
  if (entry != NULL) {
    /* Wait until the entry finishes loading, using the entry lock. */
    lock_release(&cache_lock);
    lock_acquire(&entry->entry_lock);
    await_ready(entry);
    return entry; /* entry_lock held by caller */
  }

  struct cache_entry *target = prepare_entry(sector);
  lock_release(&cache_lock);

  block_read(fs_device, sector, target->data);

  /* Finish initializing the entry under its lock, then return with entry_lock held. */
  target->dirty = false;
  target->clock_bit = true;
  target->access_count = 0;
  target->loading = false;
  cond_broadcast(&target->ready, &target->entry_lock);
  return target;
}

static struct cache_entry *get_free_entry(void) {
  for (size_t i = 0; i < CACHE_SIZE; i++) {
    struct cache_entry *entry = &cache_entries[i];
    if (!entry->valid && !entry->loading) {
      lock_acquire(&entry->entry_lock);
      entry->loading = true;
      return entry;
    }
  }
  return evict_entry();
}

static struct cache_entry *evict_entry(void) {
  while (true) {
    struct cache_entry *entry = &cache_entries[clock_hand];
    clock_hand = (clock_hand + 1) % CACHE_SIZE;

    if (entry->loading)
      continue;

    if (entry->clock_bit) {
      entry->clock_bit = false;
      continue;
    }

    lock_acquire(&entry->entry_lock);
    if (entry->loading) {
      lock_release(&entry->entry_lock);
      continue;
    }

    await_ready(entry);
    write_back(entry);
    entry->valid = false;
    entry->dirty = false;
    entry->sector = (block_sector_t)-1;
    entry->access_count = 0;
    entry->clock_bit = false;
    entry->loading = true;
    return entry;
  }
}

static void write_back(struct cache_entry *entry) {
  if (entry->valid && entry->dirty && entry->sector != (block_sector_t)-1)
    block_write(fs_device, entry->sector, entry->data);
  entry->dirty = false;
}

void cache_clear_sector(block_sector_t sector) {
  lock_acquire(&cache_lock);
  struct cache_entry *entry = lookup_entry(sector);
  if (entry != NULL) {
    await_ready(entry);
    lock_acquire(&entry->entry_lock);
    write_back(entry);
    lock_release(&entry->entry_lock);
  }
  lock_release(&cache_lock);
}

void set_pending_write_back(bool value) { pending_write_back = value; }

static void await_ready(struct cache_entry *entry) {
  while (entry->loading)
    cond_wait(&entry->ready, &entry->entry_lock);
}

static struct cache_entry *prepare_entry(block_sector_t sector) {
  struct cache_entry *entry = get_free_entry();
  entry->sector = sector;
  entry->valid = true;
  entry->dirty = false;
  entry->clock_bit = true;
  entry->access_count = 0;
  return entry;
}