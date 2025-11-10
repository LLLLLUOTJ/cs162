#include "vm/page.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "lib/debug.h"
#include "threads/malloc.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/process.h"
#include "userprog/pagedir.h"
#include "vm/frame.h"
#include "vm/swap.h"

#define MAX_STACK_BYTES (8u * 1024 * 1024)

static struct process *spt_owner(struct supplemental_page_table *spt);
static unsigned spte_hash(const struct hash_elem *e, void *aux UNUSED);
static bool spte_less(const struct hash_elem *a, const struct hash_elem *b, void *aux UNUSED);
static void spte_destroy(struct hash_elem *e, void *aux UNUSED);
static bool load_page(struct supplemental_page_entry *spte);
static bool load_from_file(struct supplemental_page_entry *spte, struct frame *frame);
static bool load_from_swap(struct supplemental_page_entry *spte, struct frame *frame);
static bool can_grow_stack(void *fault_addr, void *esp);
static struct supplemental_page_entry *spt_insert(struct supplemental_page_table *spt, struct supplemental_page_entry *spte);

static struct process *spt_owner(struct supplemental_page_table *spt) {
  if (spt == NULL) return NULL;
  return (struct process *)((uint8_t *)spt - offsetof(struct process, spt));
}

void spt_init(struct supplemental_page_table *spt) {
  lock_init(&spt->lock);
  hash_init(&spt->map, spte_hash, spte_less, NULL);
}

void spt_destroy(struct supplemental_page_table *spt) {
  if (spt == NULL) return;
  lock_acquire(&spt->lock);
  hash_destroy(&spt->map, spte_destroy);
  lock_release(&spt->lock);
}

static struct supplemental_page_entry *allocate_spte(struct supplemental_page_table *spt, void *upage,
                                                     enum page_type type, bool writable) {
  struct supplemental_page_entry *spte = calloc(1, sizeof *spte);
  if (spte == NULL)
    return NULL;

  spte->upage = upage;
  spte->type = type;
  spte->writable = writable;
  spte->loaded = false;
  spte->pinned = false;
  spte->cow = false;
  spte->owner = spt_owner(spt);
  spte->frame = NULL;
  spte->file = NULL;
  spte->file_ofs = 0;
  spte->file_read_bytes = 0;
  spte->swap_index = (size_t)-1;
  return spte;
}

struct supplemental_page_entry *spt_install_file(struct supplemental_page_table *spt, void *upage, struct file *file, 
                                                 off_t ofs, size_t read_bytes, bool writable) {
  struct supplemental_page_entry *spte = allocate_spte(spt, upage, PAGE_FILE, writable);
  if (spte == NULL)
    return NULL;

  spte->file = file;
  spte->file_ofs = ofs;
  spte->file_read_bytes = read_bytes;
  return spt_insert(spt, spte);
}

struct supplemental_page_entry *spt_install_zero(struct supplemental_page_table *spt, void *upage, bool writable) {
  struct supplemental_page_entry *spte = allocate_spte(spt, upage, PAGE_ZERO, writable);
  if (spte == NULL)
    return NULL;

  return spt_insert(spt, spte);
}

struct supplemental_page_entry *spt_install_swap(struct supplemental_page_table *spt, void *upage, 
                                                 size_t swap_index, bool writable, bool cow) {
  struct supplemental_page_entry *spte = allocate_spte(spt, upage, PAGE_SWAP, writable);
  if (spte == NULL)
    return NULL;

  spte->swap_index = swap_index;
  spte->cow = cow;
  return spt_insert(spt, spte);
}

static struct supplemental_page_entry *spt_insert(struct supplemental_page_table *spt, struct supplemental_page_entry *spte) {
  lock_acquire(&spt->lock);
  struct hash_elem *prev = hash_insert(&spt->map, &spte->hash_elem);
  lock_release(&spt->lock);
  if (prev != NULL) {
    free(spte);
    return NULL;
  }
  return spte;
}

struct supplemental_page_entry *spt_find(struct supplemental_page_table *spt, void *upage) {
  struct supplemental_page_entry lookup;
  memset(&lookup, 0, sizeof lookup);
  lookup.upage = upage;

  lock_acquire(&spt->lock);
  struct hash_elem *elem = hash_find(&spt->map, &lookup.hash_elem);
  lock_release(&spt->lock);
  return elem != NULL ? hash_entry(elem, struct supplemental_page_entry, hash_elem) : NULL;
}

bool vm_handle_page_fault(struct process *proc, void *fault_addr, void *esp) {
  if (proc == NULL || proc->pagedir == NULL)
    return false;

  if (fault_addr == NULL || !is_user_vaddr(fault_addr))
    return false;

  void *upage = pg_round_down(fault_addr);
  struct supplemental_page_entry *spte = spt_find(&proc->spt, upage);

  if (spte == NULL) {
    if (!can_grow_stack(fault_addr, esp))
      return false;
    spte = spt_install_zero(&proc->spt, upage, true);
    if (spte == NULL)
      return false;
  }

  if (spte->loaded)
    return true;

  return load_page(spte);
}

bool vm_handle_cow_fault(struct process *proc UNUSED, void *fault_addr UNUSED) {
  return false;
}

bool spt_clone(struct supplemental_page_table *dst, struct supplemental_page_table *src, struct process *child) {
  bool success = true;
  lock_acquire(&src->lock);
  struct hash_iterator it;
  hash_first(&it, &src->map);
  while (success && hash_next(&it)) {
    struct supplemental_page_entry *parent_spte = hash_entry(hash_cur(&it), struct supplemental_page_entry, hash_elem);
    struct supplemental_page_entry *child_spte = NULL;
    switch (parent_spte->type) {
      case PAGE_ZERO:
        child_spte = spt_install_zero(dst, parent_spte->upage, parent_spte->writable);
        break;
      case PAGE_FILE:
        child_spte = spt_install_file(dst, parent_spte->upage, parent_spte->file, parent_spte->file_ofs, 
            parent_spte->file_read_bytes, parent_spte->writable);
        break;
      case PAGE_SWAP:
        swap_retain(parent_spte->swap_index);
        child_spte = spt_install_swap(dst, parent_spte->upage, parent_spte->swap_index, parent_spte->writable, parent_spte->cow);
        break;
      default:
        PANIC("Unknown page type in clone");
    }

    if (child_spte == NULL) {
      success = false;
      break;
    }

    child_spte->loaded = parent_spte->loaded;

    if (parent_spte->loaded) {
      struct frame *frame = parent_spte->frame;
      if (frame == NULL) {
        success = false;
        break;
      }

      frame_pin(frame);

      if (parent_spte->writable) {
        struct frame *dup = frame_allocate();
        memcpy(dup->kpage, frame->kpage, PGSIZE);

        if (!pagedir_set_page(child->pagedir, parent_spte->upage, dup->kpage, true)) {
          frame_unpin(dup);
          frame_unpin(frame);
          success = false;
          break;
        }

        frame_attach(dup, child_spte);
        child_spte->loaded = true;
        child_spte->swap_index = (size_t)-1;
        frame_unpin(dup);
      } else {
        if (!pagedir_set_page(child->pagedir, parent_spte->upage, frame->kpage, false)) {
          frame_unpin(frame);
          success = false;
          break;
        }
        frame_attach(frame, child_spte);
        child_spte->loaded = true;
      }

      frame_unpin(frame);
    }
  }
  lock_release(&src->lock);
  return success;
}

void spt_remove_entry(struct supplemental_page_table *spt, struct supplemental_page_entry *spte) {
  if (spte == NULL)
    return;
  lock_acquire(&spt->lock);
  hash_delete(&spt->map, &spte->hash_elem);
  lock_release(&spt->lock);
  spte_destroy(&spte->hash_elem, NULL);
}

void spt_for_each(struct supplemental_page_table *spt,
                    void (*func)(struct supplemental_page_entry *, void *aux),
                    void *aux) {
  lock_acquire(&spt->lock);
  struct hash_iterator it;
  hash_first(&it, &spt->map);
  while (hash_next(&it)) {
    struct supplemental_page_entry *spte = hash_entry(hash_cur(&it), struct supplemental_page_entry, hash_elem);
    func(spte, aux);
  }
  lock_release(&spt->lock);
}

bool handle_page_fault(struct supplemental_page_table *spt,uint8_t *fault_addr,void *esp) {
  struct process *owner = spt_owner(spt);
  if (owner == NULL)
    return false;
  return vm_handle_page_fault(owner, fault_addr, esp);
}

static bool load_page(struct supplemental_page_entry *spte) {
  struct frame *frame = frame_allocate();

  bool ok = false;
  switch (spte->type) {
    case PAGE_ZERO:
      memset(frame->kpage, 0, PGSIZE);
      ok = true;
      break;
    case PAGE_FILE:
      ok = load_from_file(spte, frame);
      break;
    case PAGE_SWAP:
      ok = load_from_swap(spte, frame);
      break;
    default:
      PANIC("load_page: unknown page type");
  }

  if (!ok) {
    frame_unpin(frame);
    return false;
  }

  bool writable = spte->writable && !spte->cow;
  if (!pagedir_set_page(spte->owner->pagedir, spte->upage, frame->kpage, writable)) {
    frame_unpin(frame);
    return false;
  }

  pagedir_set_writable(spte->owner->pagedir, spte->upage, spte->writable);

  frame_attach(frame, spte);
  frame_unpin(frame);
  spte->loaded = true;
  spte->swap_index = (size_t)-1;
  return true;
}

static bool load_from_file(struct supplemental_page_entry *spte, struct frame *frame) {
  off_t bytes = file_read_at(spte->file, frame->kpage, spte->file_read_bytes, spte->file_ofs);
  if (bytes != (off_t)spte->file_read_bytes)
    return false;
  memset(frame->kpage + spte->file_read_bytes, 0, PGSIZE - spte->file_read_bytes);
  return true;
}

static bool load_from_swap(struct supplemental_page_entry *spte, struct frame *frame) {
  swap_in(spte->swap_index, frame->kpage);
  spte->swap_index = (size_t)-1;
  return true;
}

static bool can_grow_stack(void *fault_addr, void *esp) {
  uint8_t *f = fault_addr;
  return f >= (uint8_t *)esp - 32 && f < (uint8_t *)PHYS_BASE && f >= (uint8_t *)PHYS_BASE - MAX_STACK_BYTES;
}

static unsigned spte_hash(const struct hash_elem *e, void *aux UNUSED) {
  const struct supplemental_page_entry *spte =
    hash_entry(e, struct supplemental_page_entry, hash_elem);
  return hash_bytes(&spte->upage, sizeof spte->upage);
}

static bool spte_less(const struct hash_elem *a, const struct hash_elem *b, void *aux UNUSED) {
  const struct supplemental_page_entry *sa = hash_entry(a, struct supplemental_page_entry, hash_elem);
  const struct supplemental_page_entry *sb = hash_entry(b, struct supplemental_page_entry, hash_elem);
  return sa->upage < sb->upage;
}

static void spte_destroy(struct hash_elem *e, void *aux UNUSED) {
  struct supplemental_page_entry *spte = hash_entry(e, struct supplemental_page_entry, hash_elem);

  if (spte->loaded) {
    pagedir_clear_page(spte->owner->pagedir, spte->upage);
    frame_detach(spte);
  }

  if (spte->type == PAGE_SWAP && spte->swap_index != (size_t)-1)
    swap_release(spte->swap_index);

  free(spte);
}

static int mint_allocate(void) {
  for (int id = 0; id < MAX_MMAPS; id++) {
    struct thread* cur = thread_current();
    if (cur->pcb->mmap_list[id] == NULL) {
      return id;
    }
  }
  return -1;
}

int mmap(int fd, void* addr) {
  if (addr == NULL || pg_ofs(addr) != 0)
    return -1;

  struct file* file = get_file(fd);
  if (file == NULL)
    return -1;

  file = file_reopen(file);
  if (file == NULL)
    return -1;

  int len = file_length(file);
  if (len <= 0) {
    file_close(file);
    return -1;
  }

  struct thread* cur = thread_current();
  lock_acquire(&cur->pcb->mmap_lock);
  int mmap_id = mint_allocate();
  lock_release(&cur->pcb->mmap_lock);
  if (mmap_id == -1) {
    file_close(file);
    return -1;
  }

  struct supplemental_page_entry* head = NULL;
  void* uaddr = addr;
  int offset = 0;

  while (len > 0) {
    if (spt_find(&cur->pcb->spt, uaddr) != NULL) {
      if (head != NULL) {
        cur->pcb->mmap_list[mmap_id] = head;
        munmap(mmap_id, cur->pcb);
      } else {
        file_close(file);
      }
      return -1;
    }

    int read_bytes = len >= PGSIZE ? PGSIZE : len;
    struct supplemental_page_entry* spte =
      spt_install_file(&cur->pcb->spt, uaddr, file, offset, read_bytes, true);
    if (spte == NULL) {
      if (head != NULL) {
        cur->pcb->mmap_list[mmap_id] = head;
        munmap(mmap_id, cur->pcb);
      } else {
        file_close(file);
      }
      return -1;
    }

    spte->mmap_id = mmap_id;
    if (head == NULL) {
      head = spte;
      cur->pcb->mmap_list[mmap_id] = spte;
    }

    uaddr += PGSIZE;
    offset += read_bytes;
    len -= read_bytes;
  }

  return mmap_id;
}

void munmap(int mmap_id, struct process* proc) {
  if (mmap_id < 0 || mmap_id >= MAX_MMAPS)
    return;

  lock_acquire(&proc->mmap_lock);
  struct supplemental_page_entry* spte = proc->mmap_list[mmap_id];
  if (spte == NULL) {
    lock_release(&proc->mmap_lock);
    return;
  }
  proc->mmap_list[mmap_id] = NULL;
  lock_release(&proc->mmap_lock);

  struct file* file = spte->file;

  while (spte != NULL && spte->mmap_id == mmap_id) {
    if (!spte->loaded && spte->type == PAGE_SWAP && spte->swap_index != (size_t)-1) {
      if (!vm_handle_page_fault(proc, spte->upage, NULL))
        PANIC("munmap: failed to reload swapped page");
    }

    if (spte->loaded) {
      struct frame* frame = spte->frame;
      void* kaddr = frame != NULL ? frame->kpage : pagedir_get_page(proc->pagedir, spte->upage);
      bool dirty = pagedir_is_dirty(proc->pagedir, spte->upage) || spte->type == PAGE_SWAP;
      if (frame != NULL)
        frame_pin(frame);
      if (dirty && kaddr != NULL && file != NULL)
        file_write_at(file, kaddr, spte->file_read_bytes, spte->file_ofs);
      pagedir_clear_page(proc->pagedir, spte->upage);
      if (frame != NULL)
        frame_unpin(frame);
    }

    struct supplemental_page_entry* next = spt_find(&proc->spt, spte->upage + PGSIZE);
    spt_remove_entry(&proc->spt, spte);
    spte = next;
  }

  if (file != NULL)
    file_close(file);
}

void mmap_duplicate(struct supplemental_page_entry* parent, struct process* child) {
  file_reopen(parent->file);
  int mmap_id = parent->mmap_id;
  bool overlap = false;
  struct thread* cur = thread_current();
  struct supplemental_page_entry* spte = parent;
  while (spte != NULL && spte->mmap_id == mmap_id) {
    struct supplemental_page_entry* new_spte = spt_install_file(&child->spt, spte->upage, spte->file, spte->file_ofs, spte->file_read_bytes, true);
    if (new_spte == NULL) {
      PANIC("mmap_duplicate: failed to duplicate mmap");
    }
    new_spte->mmap_id = mmap_id;
    if (!overlap) {
      child->mmap_list[mmap_id] = new_spte;
    }
    overlap = overlap || (spt_find(&child->spt, spte->upage) != NULL);
    struct supplemental_page_entry* next_spte = spt_find(&cur->pcb->spt, spte->upage + PGSIZE);
    spte = next_spte;
  }
}