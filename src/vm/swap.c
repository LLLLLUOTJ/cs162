#include "vm/swap.h"
#include "devices/block.h"
#include "lib/kernel/bitmap.h"
#include "threads/vaddr.h"
#include "threads/synch.h"
#include <stdint.h>
#include <stdlib.h>

/* The number of sectors per page. */
#define SECTORS_PER_PAGE (PGSIZE / BLOCK_SECTOR_SIZE)

/* The swap device. */
static struct block *swap_block = NULL;

/* Bitmap for tracking usage of swap slots. */
static struct bitmap *swap_map;

/* Reference counts for each slot so we can share swap pages. */
static int32_t *swap_refcounts;

/* Total number of slots. */
static size_t swap_slot_count;

/* Lock for synchronizing access to the swap system. */
static struct lock swap_lock;

static void swap_release_locked(size_t swap_index) {
  ASSERT(swap_index < swap_slot_count);
  ASSERT(swap_refcounts != NULL);
  ASSERT(swap_refcounts[swap_index] > 0);

  swap_refcounts[swap_index]--;
  if (swap_refcounts[swap_index] == 0) {
    bitmap_reset(swap_map, swap_index);
  }
}


void swap_init(void) {
  swap_block = block_get_role(BLOCK_SWAP);
  if (swap_block == NULL) {
    /* No swap partition found, so we can't swap. */
    PANIC("No swap device");
    return;
  }

  /* Calculate the number of page-sized slots in the swap device. */
  swap_slot_count = block_size(swap_block) / SECTORS_PER_PAGE;

  /* Create a bitmap to manage the swap slots. */
  swap_map = bitmap_create(swap_slot_count);
  if (swap_map == NULL) {
    PANIC("Could not create swap bitmap.");
  }

  /* Initialize all slots to be free (false). */
  bitmap_set_all(swap_map, false);

  swap_refcounts = calloc(swap_slot_count, sizeof *swap_refcounts);
  if (swap_refcounts == NULL) {
    PANIC("Could not allocate swap refcount table.");
  }

  lock_init(&swap_lock);
}

/* Swaps out a page from memory to the swap disk.
   The page to be swapped is in KERNEL VIRTUAL MEMORY, pointed to by `kpage`.
   Returns the swap slot index used. Panics if no swap slots are available. */
size_t swap_out(const void *kpage) {
  ASSERT(swap_block != NULL && swap_map != NULL);

  lock_acquire(&swap_lock);

  /* Find a free swap slot. */
  size_t swap_index = bitmap_scan_and_flip(swap_map, 0, 1, false);
  if (swap_index == BITMAP_ERROR) {
    PANIC("Swap partition is full!");
  }

  ASSERT(swap_refcounts[swap_index] == 0);

  /* Write the page to the swap slot, sector by sector. */
  for (size_t i = 0; i < SECTORS_PER_PAGE; i++) {
    block_sector_t sector = swap_index * SECTORS_PER_PAGE + i;
    const void *source = (uint8_t *) kpage + i * BLOCK_SECTOR_SIZE;
    block_write(swap_block, sector, source);
  }

  swap_refcounts[swap_index] = 1;

  lock_release(&swap_lock);

  return swap_index;
}

/* Swaps in a page from the swap disk to memory.
   The destination `kpage` must be a writable kernel virtual page. */
void swap_in(size_t swap_index, void *kpage) {
  ASSERT(swap_block != NULL && swap_map != NULL);

  lock_acquire(&swap_lock);

  /* Check if the swap slot is actually in use. */
  if (!bitmap_test(swap_map, swap_index)) {
    PANIC("Invalid read from free swap slot %d.", swap_index);
  }

  /* Read the page from the swap slot, sector by sector. */
  for (size_t i = 0; i < SECTORS_PER_PAGE; i++) {
    block_sector_t sector = swap_index * SECTORS_PER_PAGE + i;
    void *destination = (uint8_t *) kpage + i * BLOCK_SECTOR_SIZE;
    block_read(swap_block, sector, destination);
  }

  swap_release_locked(swap_index);

  lock_release(&swap_lock);
}

/* Adds a reference to an existing swap slot without rewriting it. */
void swap_retain(size_t swap_index) {
  ASSERT(swap_block != NULL && swap_map != NULL);
  ASSERT(swap_index < swap_slot_count);

  lock_acquire(&swap_lock);
  ASSERT(bitmap_test(swap_map, swap_index));
  swap_refcounts[swap_index]++;
  lock_release(&swap_lock);
}

/* Releases a reference to a swap slot. Frees it when the count reaches zero. */
void swap_release(size_t swap_index) {
  ASSERT(swap_block != NULL && swap_map != NULL);
  ASSERT(swap_index < swap_slot_count);

  lock_acquire(&swap_lock);
  ASSERT(bitmap_test(swap_map, swap_index));
  swap_release_locked(swap_index);
  lock_release(&swap_lock);
}

size_t swap_refcount(size_t swap_index) {
  ASSERT(swap_index < swap_slot_count);
  return swap_refcounts[swap_index];
}