#include <debug.h>
#include <round.h>
#include <string.h>

#include "filesys/filesys.h"
#include "filesys/free-map.h"
#include "filesys/inode.h"
#include "threads/malloc.h"

/* Identifies an inode. */
#define INODE_MAGIC 0x494e4f44

/* Sector numbers that fit in one index block. */
#define PTRS_PER_SECTOR (BLOCK_SECTOR_SIZE / sizeof(block_sector_t))

/* Most sectors one inode can address: 124 + 128 * 128, about 8.06 MB. */
#define MAX_SECTORS (DIRECT_CNT + PTRS_PER_SECTOR * PTRS_PER_SECTOR)

/* Returns the number of sectors to allocate for an inode SIZE
 * bytes long. */
static inline size_t
bytes_to_sectors(off_t size)
{
    return DIV_ROUND_UP(size, BLOCK_SECTOR_SIZE);
}

/* Returns entry IDX of the index block at SECTOR. */
static block_sector_t
read_entry(block_sector_t sector, size_t idx)
{
    block_sector_t *block = malloc(BLOCK_SECTOR_SIZE);
    block_sector_t entry = 0;

    if (block != NULL) {
        block_read(fs_device, sector, block);
        entry = block[idx];
        free(block);
    }
    return entry;
}

/* Returns the sector holding data sector I of D, or -1 if it is not
 * allocated.  Does not check D's length. */
static block_sector_t
lookup(const struct inode_disk *d, size_t i)
{
    block_sector_t sector;

    if (i < DIRECT_CNT) {
        sector = d->direct[i];
    } else if (i < MAX_SECTORS && d->doubly != 0) {
        /* Double-indirect: pick the index block, then the entry in it. */
        i -= DIRECT_CNT;
        sector = read_entry(d->doubly, i / PTRS_PER_SECTOR);
        if (sector != 0) {
            sector = read_entry(sector, i % PTRS_PER_SECTOR);
        }
    } else {
        sector = 0;
    }
    return sector != 0 ? sector : (block_sector_t)-1;
}

/* Returns the block device sector that contains byte offset POS
 * within INODE.
 * Returns -1 if INODE does not contain data for a byte at offset
 * POS. */
static block_sector_t
byte_to_sector(const struct inode *inode, off_t pos)
{
    ASSERT(inode != NULL);
    if (pos < 0 || pos >= inode->data.length) {
        return -1;
    }
    return lookup(&inode->data, pos / BLOCK_SECTOR_SIZE);
}

/* If *SECTOR is 0, allocates a sector, zeroes it on disk and stores its
 * number in *SECTOR.  Returns false only if the disk is full. */
static bool
alloc_zeroed(block_sector_t *sector)
{
    static char zeros[BLOCK_SECTOR_SIZE];

    if (*sector != 0) {
        return true;
    }
    if (!free_map_allocate(1, sector)) {
        return false;
    }
    block_write(fs_device, *sector, zeros);
    return true;
}

/* Allocates zeroed sectors in D for every byte up to NEW_LENGTH,
 * starting after D's current length.  Does not change D->length; the
 * caller sets it once the new data is in place.
 *
 * On failure the sectors already allocated stay recorded in D and its
 * index blocks, so free_all() still finds them. */
static bool
extend(struct inode_disk *d, off_t new_length)
{
    size_t first = bytes_to_sectors(d->length);
    size_t last = bytes_to_sectors(new_length);
    block_sector_t *outer = NULL, *inner = NULL;
    size_t i, j;
    bool ok = false;

    if (last > MAX_SECTORS) {
        return false;
    }

    for (i = first; i < last && i < DIRECT_CNT; i++) {
        if (!alloc_zeroed(&d->direct[i])) {
            return false;
        }
    }
    if (last <= DIRECT_CNT) {
        return true;
    }

    /* Double-indirect part, in data-sector indexes past the direct ones. */
    first = first > DIRECT_CNT ? first - DIRECT_CNT : 0;
    last -= DIRECT_CNT;

    outer = malloc(BLOCK_SECTOR_SIZE);
    inner = malloc(BLOCK_SECTOR_SIZE);
    if (outer == NULL || inner == NULL || !alloc_zeroed(&d->doubly)) {
        goto done;
    }
    block_read(fs_device, d->doubly, outer);

    ok = true;
    for (j = first / PTRS_PER_SECTOR; ok && j * PTRS_PER_SECTOR < last; j++) {
        size_t lo = j * PTRS_PER_SECTOR;
        size_t k = first > lo ? first - lo : 0;
        size_t end = last - lo < PTRS_PER_SECTOR ? last - lo : PTRS_PER_SECTOR;

        if (!alloc_zeroed(&outer[j])) {
            ok = false;
            break;
        }
        block_read(fs_device, outer[j], inner);
        for (; k < end; k++) {
            if (!alloc_zeroed(&inner[k])) {
                ok = false;
                break;
            }
        }
        block_write(fs_device, outer[j], inner);
    }
    block_write(fs_device, d->doubly, outer);

done:
    free(outer);
    free(inner);
    return ok;
}

/* Releases every data and index sector D points to.  Walks pointers,
 * not D->length, so it also frees what a failed extend() left behind. */
static void
free_all(struct inode_disk *d)
{
    block_sector_t *outer, *inner;
    size_t i, j;

    for (i = 0; i < DIRECT_CNT; i++) {
        if (d->direct[i] != 0) {
            free_map_release(d->direct[i], 1);
        }
    }
    if (d->doubly == 0) {
        return;
    }

    outer = malloc(BLOCK_SECTOR_SIZE);
    inner = malloc(BLOCK_SECTOR_SIZE);
    if (outer != NULL && inner != NULL) {
        block_read(fs_device, d->doubly, outer);
        for (j = 0; j < PTRS_PER_SECTOR; j++) {
            if (outer[j] == 0) {
                continue;
            }
            block_read(fs_device, outer[j], inner);
            for (i = 0; i < PTRS_PER_SECTOR; i++) {
                if (inner[i] != 0) {
                    free_map_release(inner[i], 1);
                }
            }
            free_map_release(outer[j], 1);
        }
    }
    free(outer);
    free(inner);
    free_map_release(d->doubly, 1);
}

/* One-sector read cache per open inode.
 *
 * A reader that misses notes cache_gen, reads the disk without the lock,
 * then installs the sector only if no write happened meanwhile (the
 * generation is unchanged), so a slow reader never caches stale data. */

/* Copies SIZE bytes at OFS of SECTOR into DST if SECTOR is cached.
 * On a miss, stores the current generation in *GEN and returns false. */
static bool
cache_get(struct inode *inode, block_sector_t sector, void *dst,
          int ofs, int size, unsigned *gen)
{
    bool hit;

    lock_acquire(&inode->cache_lock);
    hit = inode->cache_sector == sector;
    if (hit) {
        memcpy(dst, inode->cache + ofs, size);
    }
    *gen = inode->cache_gen;
    lock_release(&inode->cache_lock);
    return hit;
}

/* caches DATA as the contents of SECTOR, unless a write happened since
 * the reader saw generation GEN */
static void
cache_put(struct inode *inode, block_sector_t sector, const void *data,
          unsigned gen)
{
    lock_acquire(&inode->cache_lock);
    if (inode->cache_gen == gen) {
        memcpy(inode->cache, data, BLOCK_SECTOR_SIZE);
        inode->cache_sector = sector;
    }
    lock_release(&inode->cache_lock);
}

/* called after DATA was written to SECTOR: refreshes the cached copy if
 * it is that sector, and bumps the generation so in-flight misses are not installed */
static void
cache_written(struct inode *inode, block_sector_t sector, const void *data)
{
    lock_acquire(&inode->cache_lock);
    inode->cache_gen++;
    if (inode->cache_sector == sector) {
        memcpy(inode->cache, data, BLOCK_SECTOR_SIZE);
    }
    lock_release(&inode->cache_lock);
}

/* List of open inodes, so that opening a single inode twice
 * returns the same `struct inode'. */
static struct list open_inodes;

/* Protects open_inodes and every inode's open_cnt. */
static struct lock open_inodes_lock;

/* Initializes the inode module. */
void
inode_init(void)
{
    list_init(&open_inodes);
    lock_init(&open_inodes_lock);
}

/* Initializes an inode with LENGTH bytes of data and
 * writes the new inode to sector SECTOR on the file system
 * device.  IS_DIR marks it as a directory.
 * Returns true if successful.
 * Returns false if memory or disk allocation fails. */
bool
inode_create(block_sector_t sector, off_t length, bool is_dir)
{
    struct inode_disk *disk_inode = NULL;
    bool success = false;

    ASSERT(length >= 0);

    /* If this assertion fails, the inode structure is not exactly
     * one sector in size, and you should fix that. */
    ASSERT(sizeof *disk_inode == BLOCK_SECTOR_SIZE);

    disk_inode = calloc(1, sizeof *disk_inode);
    if (disk_inode != NULL) {
        disk_inode->magic = INODE_MAGIC;
        disk_inode->is_dir = is_dir;
        if (extend(disk_inode, length)) {
            disk_inode->length = length;
            block_write(fs_device, sector, disk_inode);
            success = true;
        } else {
            free_all(disk_inode);
        }
        free(disk_inode);
    }
    return success;
}

/* Reads an inode from SECTOR
 * and returns a `struct inode' that contains it.
 * Returns a null pointer if memory allocation fails. */
struct inode *
inode_open(block_sector_t sector)
{
    struct list_elem *e;
    struct inode *inode;

    lock_acquire(&open_inodes_lock);

    /* Check whether this inode is already open. */
    for (e = list_begin(&open_inodes); e != list_end(&open_inodes);
         e = list_next(e)) {
        inode = list_entry(e, struct inode, elem);
        if (inode->sector == sector) {
            inode->open_cnt++;
            lock_release(&open_inodes_lock);
            return inode;
        }
    }

    /* Allocate memory. */
    inode = malloc(sizeof *inode);
    if (inode == NULL) {
        lock_release(&open_inodes_lock);
        return NULL;
    }

    /* Initialize. */
    list_push_front(&open_inodes, &inode->elem);
    inode->sector = sector;
    inode->open_cnt = 1;
    inode->deny_write_cnt = 0;
    inode->removed = false;
    lock_init(&inode->dir_lock);
    lock_init(&inode->grow_lock);
    lock_init(&inode->cache_lock);
    inode->cache_sector = -1;
    inode->cache_gen = 0;
    block_read(fs_device, inode->sector, &inode->data);
    lock_release(&open_inodes_lock);
    return inode;
}

/* Reopens and returns INODE. */
struct inode *
inode_reopen(struct inode *inode)
{
    if (inode != NULL) {
        lock_acquire(&open_inodes_lock);
        inode->open_cnt++;
        lock_release(&open_inodes_lock);
    }
    return inode;
}

/* Returns INODE's inode number. */
block_sector_t
inode_get_inumber(const struct inode *inode)
{
    return inode->sector;
}

/* Closes INODE and writes it to disk.
 * If this was the last reference to INODE, frees its memory.
 * If INODE was also a removed inode, frees its blocks. */
void
inode_close(struct inode *inode)
{
    bool last;

    /* Ignore null pointer. */
    if (inode == NULL) {
        return;
    }

    lock_acquire(&open_inodes_lock);
    last = --inode->open_cnt == 0;
    if (last) {
        list_remove(&inode->elem);
    }
    lock_release(&open_inodes_lock);

    /* Release resources if this was the last opener. */
    if (last) {
        /* Deallocate blocks if removed. */
        if (inode->removed) {
            free_all(&inode->data);
            free_map_release(inode->sector, 1);
        }
        free(inode);
    }
}

/* Marks INODE to be deleted when it is closed by the last caller who
 * has it open. */
void
inode_remove(struct inode *inode)
{
    ASSERT(inode != NULL);
    inode->removed = true;
}

/* Returns true if INODE has been removed. */
bool
inode_is_removed(const struct inode *inode)
{
    return inode->removed;
}

/* Returns true if INODE is a directory. */
bool
inode_is_dir(const struct inode *inode)
{
    return inode->data.is_dir;
}

/* Reads SIZE bytes from INODE into BUFFER, starting at position OFFSET.
 * Returns the number of bytes actually read, which may be less
 * than SIZE if an error occurs or end of file is reached. */
off_t
inode_read_at(struct inode *inode, void *buffer_, off_t size, off_t offset)
{
    uint8_t *buffer = buffer_;
    off_t bytes_read = 0;
    uint8_t *bounce = NULL;

    while (size > 0) {
        /* Disk sector to read, starting byte offset within sector. */
        block_sector_t sector_idx = byte_to_sector(inode, offset);
        int sector_ofs = offset % BLOCK_SECTOR_SIZE;

        /* Bytes left in inode, bytes left in sector, lesser of the two. */
        off_t inode_left = inode_length(inode) - offset;
        int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
        int min_left = inode_left < sector_left ? inode_left : sector_left;

        /* Number of bytes to actually copy out of this sector. */
        int chunk_size = size < min_left ? size : min_left;
        if (chunk_size <= 0 || sector_idx == (block_sector_t)-1) {
            break;
        }

        if (sector_ofs == 0 && chunk_size == BLOCK_SECTOR_SIZE) {
            /* Read full sector directly into caller's buffer. */
            block_read(fs_device, sector_idx, buffer + bytes_read);
        } else {
            /* Partial sector: serve it from the cache if possible,
             * otherwise read it into a bounce buffer and cache it. */
            unsigned gen;

            if (!cache_get(inode, sector_idx, buffer + bytes_read,
                           sector_ofs, chunk_size, &gen)) {
                if (bounce == NULL) {
                    bounce = malloc(BLOCK_SECTOR_SIZE);
                    if (bounce == NULL) {
                        break;
                    }
                }
                block_read(fs_device, sector_idx, bounce);
                memcpy(buffer + bytes_read, bounce + sector_ofs, chunk_size);
                cache_put(inode, sector_idx, bounce, gen);
            }
        }

        /* Advance. */
        size -= chunk_size;
        offset += chunk_size;
        bytes_read += chunk_size;
    }
    free(bounce);

    return bytes_read;
}

/* Writes SIZE bytes from BUFFER into INODE, starting at OFFSET.
 * Returns the number of bytes actually written, which may be
 * less than SIZE if the disk fills or an error occurs.
 *
 * A write past end of file first allocates zeroed sectors up to the new
 * end, so any gap reads back as zeros.  The new length is published only
 * after the data is written, so a concurrent reader never sees the new
 * length with old contents.  grow_lock makes two extending writers take
 * turns; reads and writes inside the file take no lock. */
off_t
inode_write_at(struct inode *inode, const void *buffer_, off_t size,
               off_t offset)
{
    const uint8_t *buffer = buffer_;
    off_t bytes_written = 0;
    uint8_t *bounce = NULL;
    off_t end = offset + size;
    off_t limit;
    off_t fresh = 0;     /* Sectors at or past this offset are new zeros. */
    bool growing = false;

    if (inode->deny_write_cnt || size <= 0) {
        return 0;
    }

    limit = inode_length(inode);
    if (end > limit) {
        lock_acquire(&inode->grow_lock);
        limit = inode_length(inode); /* Another writer may have grown it. */
        if (end > limit) {
            fresh = ROUND_UP(limit, BLOCK_SECTOR_SIZE);
            growing = extend(&inode->data, end);
            if (growing) {
                limit = end;
            } else {
                /* Record what was allocated, so free_all() finds it.  On
                 * success the inode is written once, at the end. */
                block_write(fs_device, inode->sector, &inode->data);
            }
        }
        if (!growing) {
            lock_release(&inode->grow_lock);
        }
    }

    while (size > 0) {
        /* Sector to write, starting byte offset within sector.  Uses
         * lookup(), not byte_to_sector(): while growing, data.length is
         * still the old length, but every sector below LIMIT exists. */
        block_sector_t sector_idx;
        int sector_ofs = offset % BLOCK_SECTOR_SIZE;

        /* Bytes left before LIMIT, bytes left in sector, lesser of the two. */
        off_t inode_left = limit - offset;
        int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
        int min_left = inode_left < sector_left ? inode_left : sector_left;

        /* Number of bytes to actually write into this sector. */
        int chunk_size = size < min_left ? size : min_left;
        if (chunk_size <= 0) {
            break;
        }

        sector_idx = lookup(&inode->data, offset / BLOCK_SECTOR_SIZE);
        if (sector_idx == (block_sector_t)-1) {
            break;
        }

        if (sector_ofs == 0 && chunk_size == BLOCK_SECTOR_SIZE) {
            /* Write full sector directly to disk. */
            block_write(fs_device, sector_idx, buffer + bytes_written);
            cache_written(inode, sector_idx, buffer + bytes_written);
        } else {
            unsigned gen;

            /* We need a bounce buffer. */
            if (bounce == NULL) {
                bounce = malloc(BLOCK_SECTOR_SIZE);
                if (bounce == NULL) {
                    break;
                }
            }

            /* If the sector contains data before or after the chunk
             * we're writing, start from its current contents: the
             * cached copy, or the disk.  A sector this write just
             * allocated, or a fully overwritten one, starts as zeros. */
            if ((sector_ofs > 0 || chunk_size < sector_left)
                && !(growing && offset - sector_ofs >= fresh)) {
                if (!cache_get(inode, sector_idx, bounce, 0,
                               BLOCK_SECTOR_SIZE, &gen)) {
                    block_read(fs_device, sector_idx, bounce);
                }
            } else {
                memset(bounce, 0, BLOCK_SECTOR_SIZE);
            }
            memcpy(bounce + sector_ofs, buffer + bytes_written, chunk_size);
            block_write(fs_device, sector_idx, bounce);
            cache_written(inode, sector_idx, bounce);
        }

        /* Advance. */
        size -= chunk_size;
        offset += chunk_size;
        bytes_written += chunk_size;
    }
    free(bounce);

    if (growing) {
        inode->data.length = limit;
        block_write(fs_device, inode->sector, &inode->data);
        lock_release(&inode->grow_lock);
    }

    return bytes_written;
}

/* Disables writes to INODE.
 * May be called at most once per inode opener. */
void
inode_deny_write(struct inode *inode)
{
    inode->deny_write_cnt++;
    ASSERT(inode->deny_write_cnt <= inode->open_cnt);
}

/* Re-enables writes to INODE.
 * Must be called once by each inode opener who has called
 * inode_deny_write() on the inode, before closing the inode. */
void
inode_allow_write(struct inode *inode)
{
    ASSERT(inode->deny_write_cnt > 0);
    ASSERT(inode->deny_write_cnt <= inode->open_cnt);
    inode->deny_write_cnt--;
}

/* Returns the length, in bytes, of INODE's data. */
off_t
inode_length(const struct inode *inode)
{
    return inode->data.length;
}
