#ifndef VM_SWAP_H
#define VM_SWAP_H

#include <stddef.h>

/* Initializes the swap system. */
void swap_init(void);

/* Swaps out a page from memory to the swap disk.
   Returns the swap slot index used. */
size_t swap_out(const void *kpage);

/* Swaps in a page from the swap disk to memory. */
void swap_in(size_t swap_index, void *kpage);

/* Increments the reference count for a swap slot that is being shared. */
void swap_retain(size_t swap_index);

/* Releases a reference to a swap slot, freeing it when the count hits zero. */
void swap_release(size_t swap_index);

/* Returns the current reference count for diagnostics. */
size_t swap_refcount(size_t swap_index);

#endif /* vm/swap.h */
