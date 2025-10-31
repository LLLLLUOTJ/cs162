#ifndef VM_FRAME_H
#define VM_FRAME_H

#include <stddef.h>
#include "lib/kernel/list.h"

struct supplemental_page_entry;

struct frame {
  void *kpage;               /* Backing kernel address. */
  struct list sharers;       /* SPTEs currently mapped to this frame. */
  size_t pin_count;          /* Number of active pins. */
};

void frame_table_init(void);
struct frame *frame_allocate(void);
void frame_attach(struct frame *frame, struct supplemental_page_entry *spte);
void frame_detach(struct supplemental_page_entry *spte);
void frame_pin(struct frame *frame);
void frame_unpin(struct frame *frame);
size_t frame_share_count(const struct frame *frame);
struct supplemental_page_entry *frame_single_sharer(struct frame *frame);

#endif /* VM_FRAME_H */