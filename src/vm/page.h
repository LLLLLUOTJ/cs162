#ifndef VM_PAGE_H
#define VM_PAGE_H

#include <hash.h>
#include <stdbool.h>
#include <stddef.h>
#include "filesys/off_t.h"
#include "lib/kernel/list.h"
#include "threads/synch.h"


struct file;
struct frame;
struct process;

enum page_type {
    PAGE_ZERO,
    PAGE_FILE,
    PAGE_SWAP
};

struct supplemental_page_entry {
    void *upage;                      /* User virtual page address. */
    enum page_type type;              /* Backing type. */
    bool writable;                    /* Original writability. */
    bool loaded;                      /* Present in memory. */
    bool pinned;                      /* Prevent eviction while true. */
    bool cow;                         /* Subject to copy-on-write. */

    struct process *owner;            /* Owning process. */
    struct frame *frame;              /* Frame currently holding the data. */

    struct hash_elem hash_elem;       /* Hash table linkage. */
    struct list_elem frame_elem;      /* Entry inside frame sharer list. */

    struct file *file;                /* FILE backing (PAGE_FILE). */
    off_t file_ofs;                   /* Offset within FILE. */
    size_t file_read_bytes;           /* Bytes to read from FILE. */
    size_t swap_index;                /* Swap slot id (PAGE_SWAP). */
    int mmap_id;                       /* ID of the mmap this page belongs to (if any). */
};

struct supplemental_page_table {
    struct lock lock;                 /* Synchronises table access. */
    struct hash map;                  /* upage -> supplemental_page_entry. */
};

void spt_init(struct supplemental_page_table *spt);
void spt_destroy(struct supplemental_page_table *spt);

struct supplemental_page_entry *spt_install_file(struct supplemental_page_table *spt, void *upage, struct file *file, 
                                                 off_t ofs, size_t read_bytes, bool writable);

struct supplemental_page_entry *spt_install_zero(struct supplemental_page_table *spt, void *upage, bool writable);

struct supplemental_page_entry *spt_install_swap(struct supplemental_page_table *spt, void *upage, size_t swap_index, 
                                                 bool writable, bool cow);

struct supplemental_page_entry *spt_find(struct supplemental_page_table *spt, void *upage);

bool vm_handle_page_fault(struct process *proc, void *fault_addr, void *esp);
bool vm_handle_cow_fault(struct process *proc, void *fault_addr);

bool spt_clone(struct supplemental_page_table *dst, struct supplemental_page_table *src, struct process *child);

void spt_remove_entry(struct supplemental_page_table *spt, struct supplemental_page_entry *spte);

void spt_for_each(struct supplemental_page_table *spt, void (*func)(struct supplemental_page_entry *, void *aux), void *aux);

/* Compatibility helpers for legacy call-sites. */
bool handle_page_fault(struct supplemental_page_table *spt, uint8_t *fault_addr, void *esp);

int mmap(int fd, void* addr);
void munmap(int mmap_id, struct process* proc);

#endif /* vm/page.h */