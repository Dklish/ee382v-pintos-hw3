#ifndef FILESYS_INODE_H
#define FILESYS_INODE_H

#include <list.h>
#include <stdbool.h>

#include "devices/block.h"
#include "filesys/off_t.h"
#include "threads/synch.h"

struct bitmap;

/* Block pointers in an inode: 124 direct, then one double-indirect. */
#define DIRECT_CNT 124

/* On-disk inode.
 * Must be exactly BLOCK_SECTOR_SIZE bytes long.
 * A pointer of 0 means "not allocated"; sector 0 holds the free map,
 * so it is never a data sector. */
struct inode_disk {
    off_t          length;             /* File size in bytes. */
    unsigned       magic;              /* Magic number. */
    uint32_t       is_dir;             /* 1 if this inode is a directory. */
    block_sector_t direct[DIRECT_CNT]; /* First 62 KB of data. */
    block_sector_t doubly;             /* Index of indexes for the rest. */
};

/* In-memory inode. */
struct inode {
    struct list_elem  elem;           /* Element in inode list. */
    block_sector_t    sector;         /* Sector number of disk location. */
    int               open_cnt;       /* Number of openers. */
    bool              removed;        /* True if deleted, false otherwise. */
    int               deny_write_cnt; /* 0: writes ok, >0: deny writes. */
    struct lock       dir_lock;       /* Serializes directory operations. */
    struct lock       grow_lock;      /* Held while extending the file. */
    struct lock       cache_lock;     /* Protects the three fields below. */
    block_sector_t    cache_sector;   /* Sector in CACHE, or -1 if empty. */
    unsigned          cache_gen;      /* Bumped by every write. */
    uint8_t           cache[BLOCK_SECTOR_SIZE];
    struct inode_disk data;           /* Inode content. */
};

void inode_init(void);
bool inode_create(block_sector_t, off_t, bool is_dir);
struct inode *inode_open(block_sector_t);
struct inode *inode_reopen(struct inode *);
block_sector_t inode_get_inumber(const struct inode *);
void inode_close(struct inode *);
void inode_remove(struct inode *);
bool inode_is_removed(const struct inode *);
bool inode_is_dir(const struct inode *);
off_t inode_read_at(struct inode *, void *, off_t size, off_t offset);
off_t inode_write_at(struct inode *, const void *, off_t size, off_t offset);
void inode_deny_write(struct inode *);
void inode_allow_write(struct inode *);
off_t inode_length(const struct inode *);

#endif /* filesys/inode.h */
