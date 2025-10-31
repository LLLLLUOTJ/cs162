#include "vm/frame.h"

#include <string.h>

#include "lib/debug.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#include "vm/page.h"
#include "vm/swap.h"

struct frame_pool {
  struct frame *frames;
  size_t count;
  size_t clock_hand;
  struct lock lock;
};

static struct frame_pool pool;

static struct frame* frame_find_free_locked(void);
static struct frame* frame_evict_locked(void);
static bool frame_is_free(const struct frame *frame);
static bool frame_should_skip(const struct frame *frame);
static void frame_write_back_locked(struct frame *frame);

void frame_table_init(void) {
  lock_init(&pool.lock);
  pool.count = 0;
  pool.clock_hand = 0;

  size_t capacity = 64;
  void **pages = malloc(sizeof *pages * capacity);
  if (pages == NULL)
    PANIC("frame_table_init: out of memory");

  void *kpage;
  while ((kpage = palloc_get_page(PAL_USER)) != NULL) {
	/* dynamically grow the array of pages */
    if (pool.count == capacity) {
      size_t new_capacity = capacity * 2;
      void **grown = malloc(sizeof *grown * new_capacity);
      if (grown == NULL)
        PANIC("frame_table_init: grow failed");
      memcpy(grown, pages, sizeof *pages * capacity);
      free(pages);
      pages = grown;
      capacity = new_capacity;
    }
    pages[pool.count++] = kpage;
  }

  pool.frames = calloc(pool.count, sizeof *pool.frames);
  if (pool.frames == NULL)
    PANIC("frame_table_init: frame table allocation failed");

  for (size_t i = 0; i < pool.count; i++) {
    pool.frames[i].kpage = pages[i];
    list_init(&pool.frames[i].sharers);
    pool.frames[i].pin_count = 0;
  }

  free(pages);
}

struct frame *frame_allocate(void) {
  lock_acquire(&pool.lock);
  struct frame *frame = frame_find_free_locked();
  if (frame == NULL)
    frame = frame_evict_locked();

  if (frame == NULL)
    PANIC("frame_allocate: no frame available");

  frame->pin_count = 1;
  lock_release(&pool.lock);
  memset(frame->kpage, 0xcc, PGSIZE); /* Fill with junk until caller overwrites. */
  return frame;
}

/* Attaches FRAME to SPTE, adding SPTE to FRAME's sharers list. */
void frame_attach(struct frame *frame, struct supplemental_page_entry *spte) {
  ASSERT(frame != NULL);
  ASSERT(spte != NULL);

  lock_acquire(&pool.lock);
  list_push_back(&frame->sharers, &spte->frame_elem);
  spte->frame = frame;
  lock_release(&pool.lock);
}

void frame_detach(struct supplemental_page_entry *spte) {
  if (spte == NULL || spte->frame == NULL)
    return;

  lock_acquire(&pool.lock);
  if (spte->frame != NULL) {
    list_remove(&spte->frame_elem);
    spte->frame = NULL;
  }
  lock_release(&pool.lock);
}

void frame_pin(struct frame *frame) {
  if (frame == NULL)
    return;

  lock_acquire(&pool.lock);
  frame->pin_count++;
  lock_release(&pool.lock);
}

void frame_unpin(struct frame *frame) {
  if (frame == NULL)
    return;

  lock_acquire(&pool.lock);
  ASSERT(frame->pin_count > 0);
  frame->pin_count--;
  lock_release(&pool.lock);
}

size_t frame_share_count(const struct frame *frame) {
  ASSERT(frame != NULL);
  lock_acquire(&pool.lock);
  size_t size = list_size(&frame->sharers);
  lock_release(&pool.lock);
  return size;
}

struct supplemental_page_entry *frame_single_sharer(struct frame *frame) {
  struct supplemental_page_entry *result = NULL;
  lock_acquire(&pool.lock);
  if (!list_empty(&frame->sharers) && list_size(&frame->sharers) == 1)
    result = list_entry(list_front(&frame->sharers), struct supplemental_page_entry, frame_elem);
  lock_release(&pool.lock);
  return result;
}

static struct frame *frame_find_free_locked(void) {
  for (size_t i = 0; i < pool.count; i++) {
    struct frame *frame = &pool.frames[i];
    if (frame_is_free(frame))
      return frame;
  }
  return NULL;
}

static struct frame *frame_evict_locked(void) {
  const size_t start = pool.clock_hand;
  while (true) {
    struct frame *frame = &pool.frames[pool.clock_hand];
    pool.clock_hand = (pool.clock_hand + 1) % pool.count;

    if (frame_should_skip(frame)) {
      continue;
    }

    frame_write_back_locked(frame);
    frame->pin_count = 1;
    return frame;
  }
}

static bool frame_is_free(const struct frame *frame) {
  return list_empty(&frame->sharers) && frame->pin_count == 0;
}

static bool frame_should_skip(const struct frame *frame) {
  if (frame_is_free(frame))
    return false;

  if (frame->pin_count > 0)
	return true;

  bool accessed = false;
  for (struct list_elem *e = list_begin(&frame->sharers); e != list_end(&frame->sharers); e = list_next(e)) {
    struct supplemental_page_entry *spte = list_entry(e, struct supplemental_page_entry, frame_elem);
    if (pagedir_is_accessed(spte->owner->pagedir, spte->upage)) {
      pagedir_set_accessed(spte->owner->pagedir, spte->upage, false);
      accessed = true;
    }
  }
  return accessed;
}

static void frame_write_back_locked(struct frame *frame) {
  if (frame_is_free(frame))
    return;

  bool need_swap = false;
  size_t swap_index = 0;

  /* Determine whether we must preserve the page via swap. */
  for (struct list_elem *e = list_begin(&frame->sharers); e != list_end(&frame->sharers); e = list_next(e)) {
    struct supplemental_page_entry *spte = list_entry(e, struct supplemental_page_entry, frame_elem);
    bool dirty = pagedir_is_dirty(spte->owner->pagedir, spte->upage);
    if (dirty || spte->type == PAGE_ZERO || spte->type == PAGE_SWAP) {
      need_swap = true;
      break;
    }
    if (spte->type == PAGE_FILE && spte->writable) {
      need_swap = dirty;
      if (need_swap)
        break;
    }
  }

  if (need_swap)
    swap_index = swap_out(frame->kpage);

  size_t remaining = list_size(&frame->sharers);

  struct list_elem *e = list_begin(&frame->sharers);
  while (e != list_end(&frame->sharers)) {
    struct supplemental_page_entry *spte = list_entry(e, struct supplemental_page_entry, frame_elem);
    struct list_elem *next = list_next(e);
    if (remaining == 0)
      PANIC("frame_write_back_locked: accounting underflow");
    remaining--;

    pagedir_clear_page(spte->owner->pagedir, spte->upage);
    spte->loaded = false;
    spte->frame = NULL;
    spte->pinned = false;

    if (need_swap) {
      spte->type = PAGE_SWAP;
      spte->swap_index = swap_index;
      spte->cow = false;
      if (remaining > 0) {
        swap_retain(swap_index);
      }
    } else {
      spte->swap_index = (size_t)-1;
      /* Clean file-backed or zero page can be reconstructed lazily. */
    }

    list_remove(&spte->frame_elem);
    e = next;
  }

  list_init(&frame->sharers);
}
