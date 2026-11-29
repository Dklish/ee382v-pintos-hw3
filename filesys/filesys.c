#include <debug.h>
#include <stdio.h>
#include <string.h>

#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "filesys/free-map.h"
#include "filesys/inode.h"
#include "threads/malloc.h"
#include "threads/thread.h"

/* Partition that contains the file system. */
struct block *fs_device;

static void do_format(void);
static struct dir *resolve(const char *path, char name[NAME_MAX + 1]);
static struct inode *path_lookup(const char *path);

/* Initializes the file system module.
 * If FORMAT is true, reformats the file system. */
void
filesys_init(bool format)
{
    fs_device = block_get_role(BLOCK_FILESYS);
    if (fs_device == NULL) {
        PANIC("No file system device found, can't initialize file system.");
    }

    inode_init();
    free_map_init();

    if (format) {
        do_format();
    }

    free_map_open();
}

/* Shuts down the file system module, writing any unwritten data
 * to disk. */
void
filesys_done(void)
{
    free_map_close();
}

/* Opens the directory holding the last component of PATH and
 * copies that component into NAME.  NAME is "." when PATH names a
 * directory by itself, as "/" does.  Relative paths start at the
 * current directory.  Returns a null pointer if PATH is empty, a
 * component is too long, or a directory along the way is missing. */
static struct dir *
resolve(const char *path, char name[NAME_MAX + 1])
{
    struct dir *cwd = thread_current()->cwd;
    struct dir *dir;
    struct inode *inode;
    char *copy, *token, *next, *save;
    size_t len = strlen(path) + 1;

    if (*path == '\0') {
        return NULL;
    }
    copy = malloc(len);
    if (copy == NULL) {
        return NULL;
    }
    strlcpy(copy, path, len);

    if (path[0] == '/' || cwd == NULL) {
        dir = dir_open_root();
    } else {
        dir = dir_reopen(cwd);
    }

    strlcpy(name, ".", NAME_MAX + 1);
    for (token = strtok_r(copy, "/", &save); dir != NULL && token != NULL;
         token = next) {
        next = strtok_r(NULL, "/", &save);
        if (strlen(token) > NAME_MAX) {
            dir_close(dir);
            dir = NULL;
        } else if (next == NULL) {
            strlcpy(name, token, NAME_MAX + 1);
        } else if (!dir_lookup(dir, token, &inode) || !inode_is_dir(inode)) {
            inode_close(inode);
            dir_close(dir);
            dir = NULL;
        } else {
            dir_close(dir);
            dir = dir_open(inode);
        }
    }
    free(copy);
    return dir;
}

/* Returns an open inode for PATH, or a null pointer. */
static struct inode *
path_lookup(const char *path)
{
    char name[NAME_MAX + 1];
    struct dir *dir = resolve(path, name);
    struct inode *inode = NULL;

    if (dir != NULL) {
        if (strcmp(name, ".")) {
            dir_lookup(dir, name, &inode);
        } else if (!inode_is_removed(dir_get_inode(dir))) {
            inode = inode_reopen(dir_get_inode(dir));
        }
    }
    dir_close(dir);
    return inode;
}

/* Creates a file or, if IS_DIR, a directory at PATH, with the
 * given INITIAL_SIZE.
 * Returns true if successful, false otherwise.
 * Fails if PATH already exists, if its parent directory does not,
 * or if internal memory allocation fails. */
bool
filesys_create(const char *path, off_t initial_size, bool is_dir)
{
    char name[NAME_MAX + 1];
    struct dir *dir = resolve(path, name);
    block_sector_t inode_sector = 0;
    bool created = false;
    bool success = false;

    if (dir != NULL && strcmp(name, ".") && strcmp(name, "..")
        && free_map_allocate(1, &inode_sector)) {
        if (is_dir) {
            created = dir_create(inode_sector, 16,
                                 inode_get_inumber(dir_get_inode(dir)));
        } else {
            created = inode_create(inode_sector, initial_size, false);
        }
        success = created && dir_add(dir, name, inode_sector);
    }

    if (!success && inode_sector != 0) {
        if (created) {
            /* Frees the inode's data blocks as well as its sector. */
            struct inode *inode = inode_open(inode_sector);
            inode_remove(inode);
            inode_close(inode);
        } else {
            free_map_release(inode_sector, 1);
        }
    }
    dir_close(dir);

    return success;
}

/* Opens the file or directory at PATH.
 * Returns the new file if successful or a null pointer
 * otherwise. */
struct file *
filesys_open(const char *path)
{
    return file_open(path_lookup(path));
}

/* Deletes the file or empty directory at PATH.
 * Returns true if successful, false on failure. */
bool
filesys_remove(const char *path)
{
    char name[NAME_MAX + 1];
    struct dir *dir = resolve(path, name);
    bool success = dir != NULL && dir_remove(dir, name);

    dir_close(dir);

    return success;
}

/* Changes the current thread's working directory to PATH.
 * Returns true if successful, false on failure. */
bool
filesys_chdir(const char *path)
{
    struct thread *cur = thread_current();
    struct inode *inode = path_lookup(path);
    struct dir *dir;

    if (inode == NULL || !inode_is_dir(inode)) {
        inode_close(inode);
        return false;
    }
    dir = dir_open(inode);
    if (dir == NULL) {
        return false;
    }
    dir_close(cur->cwd);
    cur->cwd = dir;
    return true;
}

/* Formats the file system. */
static void
do_format(void)
{
    printf("Formatting file system...");
    free_map_create();
    if (!dir_create(ROOT_DIR_SECTOR, 16, ROOT_DIR_SECTOR)) {
        PANIC("root directory creation failed");
    }
    free_map_close();
    printf("done.\n");
}
