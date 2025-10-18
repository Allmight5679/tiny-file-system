// tiny_file_system_chat.c
// A minimal in-memory filesystem using FUSE3.
// Build:  gcc -Wall -Wextra -O2 tiny_file_system_chat.c -o tinyfs `pkg-config fuse3 --cflags --libs`
// Run:    ./tinyfs <mountpoint>
// Unmount: fusermount3 -u <mountpoint>   (Linux)  |  umount <mountpoint> (macOS with macFUSE)

#define FUSE_USE_VERSION 39

#include <fuse3/fuse.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

// ------------------------- data structures -------------------------

typedef enum { TFS_DIR = 1, TFS_FILE = 2 } tfs_kind;

typedef struct tfs_node {
    char *name;                    // basename (no '/')
    tfs_kind kind;

    // stat-like metadata
    mode_t mode;
    uid_t uid;
    gid_t gid;
    nlink_t nlink;
    off_t size;

    struct timespec atime, mtime, ctime;

    // tree links
    struct tfs_node *parent;
    struct tfs_node *sibling;

    // directory children
    struct tfs_node *children;

    // file payload
    char *data;
    size_t capacity;
} tfs_node;

// a single global tree with a root; guarded by a mutex
static tfs_node *g_root = NULL;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// ------------------------- time helpers -------------------------

static struct timespec now_timespec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts;
}

static void touch_atime(tfs_node *n) { n->atime = now_timespec(); }
static void touch_mctime(tfs_node *n) { n->mtime = n->ctime = now_timespec(); }
static void touch_all(tfs_node *n) { n->atime = n->mtime = n->ctime = now_timespec(); }

// ------------------------- node helpers -------------------------

static tfs_node *node_new(const char *name, tfs_kind kind, mode_t mode, uid_t uid, gid_t gid) {
    tfs_node *n = calloc(1, sizeof(*n));
    if (!n) return NULL;
    n->name = strdup(name ? name : "");
    if (!n->name) { free(n); return NULL; }
    n->kind = kind;
    n->mode = mode;
    n->uid = uid;
    n->gid = gid;
    n->nlink = (kind == TFS_DIR) ? 2 : 1; // directory: "." and its own entry in parent
    n->size = 0;
    n->data = NULL;
    n->capacity = 0;
    n->parent = NULL;
    n->sibling = NULL;
    n->children = NULL;
    touch_all(n);
    return n;
}

static void node_free_recursive(tfs_node *n) {
    if (!n) return;
    // free children
    tfs_node *ch = n->children;
    while (ch) {
        tfs_node *next = ch->sibling;
        node_free_recursive(ch);
        ch = next;
    }
    free(n->data);
    free(n->name);
    free(n);
}

static int dir_add_child(tfs_node *dir, tfs_node *child) {
    if (!dir || dir->kind != TFS_DIR || !child) return -EINVAL;
    child->sibling = dir->children;
    dir->children = child;
    child->parent = dir;
    dir->nlink++; // each subdir increases parent's link count
    touch_mctime(dir);
    return 0;
}

static int dir_remove_child(tfs_node *dir, const char *name, tfs_node **out_removed) {
    if (!dir || dir->kind != TFS_DIR) return -ENOTDIR;
    tfs_node *prev = NULL, *cur = dir->children;
    while (cur) {
        if (strcmp(cur->name, name) == 0) {
            if (prev) prev->sibling = cur->sibling; else dir->children = cur->sibling;
            cur->sibling = NULL;
            cur->parent = NULL;
            if (cur->kind == TFS_DIR) {
                if (dir->nlink > 0) dir->nlink--;
            }
            touch_mctime(dir);
            if (out_removed) *out_removed = cur;
            return 0;
        }
        prev = cur;
        cur = cur->sibling;
    }
    return -ENOENT;
}

static tfs_node *dir_lookup(tfs_node *dir, const char *name) {
    if (!dir || dir->kind != TFS_DIR) return NULL;
    for (tfs_node *c = dir->children; c; c = c->sibling)
        if (strcmp(c->name, name) == 0) return c;
    return NULL;
}

// Normalize multiple slashes; return pointer past leading '/'.
static const char *skip_slashes(const char *p) {
    while (*p == '/') p++;
    return p;
}

// Resolve absolute path to node; returns NULL if any component missing.
static tfs_node *path_resolve(const char *path) {
    if (!path || path[0] != '/') return NULL;
    const char *p = skip_slashes(path);
    if (*p == '\0') return g_root; // "/"

    tfs_node *cur = g_root;
    char comp[256];

    while (*p) {
        size_t i = 0;
        while (*p && *p != '/' && i + 1 < sizeof(comp)) comp[i++] = *p++;
        comp[i] = '\0';
        if (i == 0) { p = skip_slashes(p); continue; }
        if (cur->kind != TFS_DIR) return NULL;
        cur = dir_lookup(cur, comp);
        if (!cur) return NULL;
        p = skip_slashes(p);
    }
    return cur;
}

// Split "/a/b/c" -> parent "/a/b" (node*), base "c" (out_base buffer).
static int path_parent_basename(const char *path, tfs_node **out_parent, char *out_base, size_t out_base_sz) {
    if (!path || path[0] != '/') return -EINVAL;
    if (!out_parent || !out_base || out_base_sz == 0) return -EINVAL;

    // root?
    if (strcmp(path, "/") == 0) return -EINVAL;

    char tmp[1024];
    strncpy(tmp, path, sizeof(tmp));
    tmp[sizeof(tmp)-1] = '\0';

    // strip trailing slashes (but keep "/" if that's all)
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len-1] == '/') { tmp[--len] = '\0'; }

    // find last slash
    char *slash = strrchr(tmp, '/');
    if (!slash) return -EINVAL;

    char *base = slash + 1;
    if (*base == '\0') return -EINVAL;

    // parent path is empty => "/"
    if (slash == tmp) {
        *out_parent = g_root;
    } else {
        *slash = '\0';
        *out_parent = path_resolve(tmp);
    }

    if (!*out_parent || (*out_parent)->kind != TFS_DIR) return -ENOENT;

    strncpy(out_base, base, out_base_sz);
    out_base[out_base_sz-1] = '\0';
    return 0;
}

// Ensure file buffer capacity
static int file_reserve(tfs_node *n, size_t need) {
    if (!n || n->kind != TFS_FILE) return -EINVAL;
    if (need <= n->capacity) return 0;
    size_t newcap = n->capacity ? n->capacity : 4096;
    while (newcap < need) {
        if (newcap > (SIZE_MAX / 2)) return -EFBIG;
        newcap *= 2;
    }
    char *nd = realloc(n->data, newcap);
    if (!nd) return -ENOMEM;
    // zero the new tail region
    if (newcap > n->capacity) {
        memset(nd + n->capacity, 0, newcap - n->capacity);
    }
    n->data = nd;
    n->capacity = newcap;
    return 0;
}

// ------------------------- FUSE ops -------------------------

static int tfs_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi) {
    (void)fi;
    memset(stbuf, 0, sizeof(*stbuf));

    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }

    stbuf->st_mode = n->mode;
    stbuf->st_uid = n->uid;
    stbuf->st_gid = n->gid;
    stbuf->st_nlink = n->nlink;
    stbuf->st_size = n->size;
    stbuf->st_atim = n->atime;
    stbuf->st_mtim = n->mtime;
    stbuf->st_ctim = n->ctime;

    if (n->kind == TFS_DIR) {
        // A simple approximation: directory size = number of children * 32
        size_t count = 0; for (tfs_node *c = n->children; c; c = c->sibling) count++;
        stbuf->st_size = (off_t)(2 + count) * 32; // +2 for "." and ".."
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int tfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t off,
                       struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    (void)off; (void)fi; (void)flags;

    pthread_mutex_lock(&g_lock);
    tfs_node *dir = path_resolve(path);
    if (!dir) { pthread_mutex_unlock(&g_lock); return -ENOENT; }
    if (dir->kind != TFS_DIR) { pthread_mutex_unlock(&g_lock); return -ENOTDIR; }

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    for (tfs_node *c = dir->children; c; c = c->sibling) {
        struct stat st;
        memset(&st, 0, sizeof(st));
        st.st_mode = c->mode;
        st.st_nlink = c->nlink;
        st.st_size = c->size;
        st.st_uid = c->uid;
        st.st_gid = c->gid;
        st.st_atim = c->atime;
        st.st_mtim = c->mtime;
        st.st_ctim = c->ctime;
        filler(buf, c->name, &st, 0, 0);
    }

    touch_atime(dir);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int tfs_mkdir(const char *path, mode_t mode) {
    pthread_mutex_lock(&g_lock);
    tfs_node *parent = NULL;
    char base[256];
    int rc = path_parent_basename(path, &parent, base, sizeof(base));
    if (rc != 0) { pthread_mutex_unlock(&g_lock); return rc; }

    if (dir_lookup(parent, base)) { pthread_mutex_unlock(&g_lock); return -EEXIST; }

    uid_t uid = fuse_get_context()->uid;
    gid_t gid = fuse_get_context()->gid;
    tfs_node *n = node_new(base, TFS_DIR, (mode & 07777) | S_IFDIR, uid, gid);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOMEM; }

    rc = dir_add_child(parent, n);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int tfs_rmdir(const char *path) {
    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }
    if (n == g_root) { pthread_mutex_unlock(&g_lock); return -EBUSY; }
    if (n->kind != TFS_DIR) { pthread_mutex_unlock(&g_lock); return -ENOTDIR; }
    if (n->children) { pthread_mutex_unlock(&g_lock); return -ENOTEMPTY; }

    tfs_node *parent = n->parent;
    tfs_node *removed = NULL;
    int rc = dir_remove_child(parent, n->name, &removed);
    if (rc == 0) node_free_recursive(removed);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int tfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)fi;
    pthread_mutex_lock(&g_lock);
    tfs_node *parent = NULL;
    char base[256];
    int rc = path_parent_basename(path, &parent, base, sizeof(base));
    if (rc != 0) { pthread_mutex_unlock(&g_lock); return rc; }
    if (dir_lookup(parent, base)) { pthread_mutex_unlock(&g_lock); return -EEXIST; }

    uid_t uid = fuse_get_context()->uid;
    gid_t gid = fuse_get_context()->gid;

    tfs_node *n = node_new(base, TFS_FILE, (mode & 07777) | S_IFREG, uid, gid);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOMEM; }

    rc = dir_add_child(parent, n);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int tfs_open(const char *path, struct fuse_file_info *fi) {
    (void)fi;
    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }
    if (n->kind != TFS_FILE) { pthread_mutex_unlock(&g_lock); return -EISDIR; }
    touch_atime(n);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int tfs_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    (void)fi;
    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }
    if (n->kind != TFS_FILE) { pthread_mutex_unlock(&g_lock); return -EISDIR; }

    if ((size_t)offset >= (size_t)n->size) { pthread_mutex_unlock(&g_lock); return 0; }
    size_t avail = (size_t)n->size - (size_t)offset;
    size_t toread = size < avail ? size : avail;
    if (toread > 0) memcpy(buf, n->data + offset, toread);
    touch_atime(n);
    pthread_mutex_unlock(&g_lock);
    return (int)toread;
}

static int tfs_write(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    (void)fi;
    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }
    if (n->kind != TFS_FILE) { pthread_mutex_unlock(&g_lock); return -EISDIR; }

    size_t end = (size_t)offset + size;
    int rc = file_reserve(n, end);
    if (rc != 0) { pthread_mutex_unlock(&g_lock); return rc; }
    memcpy(n->data + offset, buf, size);
    if ((off_t)end > n->size) n->size = (off_t)end;
    touch_mctime(n);
    pthread_mutex_unlock(&g_lock);
    return (int)size;
}

static int tfs_unlink(const char *path) {
    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }
    if (n->kind != TFS_FILE) { pthread_mutex_unlock(&g_lock); return -EISDIR; }
    if (n == g_root) { pthread_mutex_unlock(&g_lock); return -EPERM; }

    tfs_node *parent = n->parent;
    tfs_node *removed = NULL;
    int rc = dir_remove_child(parent, n->name, &removed);
    if (rc == 0) node_free_recursive(removed);
    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int tfs_rename(const char *from, const char *to, unsigned int flags) {
    // We implement simple POSIX rename semantics (no RENAME_EXCHANGE, etc.)
    if (flags != 0) return -EINVAL;

    pthread_mutex_lock(&g_lock);

    tfs_node *src = path_resolve(from);
    if (!src) { pthread_mutex_unlock(&g_lock); return -ENOENT; }

    tfs_node *dst_parent = NULL;
    char dst_base[256];
    int rc = path_parent_basename(to, &dst_parent, dst_base, sizeof(dst_base));
    if (rc != 0) { pthread_mutex_unlock(&g_lock); return rc; }

    // If destination exists:
    tfs_node *existing = dir_lookup(dst_parent, dst_base);
    if (existing) {
        if (src->kind != existing->kind) { pthread_mutex_unlock(&g_lock); return -EISDIR; }
        // If dir, must be empty
        if (existing->kind == TFS_DIR && existing->children) { pthread_mutex_unlock(&g_lock); return -ENOTEMPTY; }
        tfs_node *tmp = NULL;
        (void)dir_remove_child(dst_parent, dst_base, &tmp);
        if (tmp) node_free_recursive(tmp);
    }

    // detach src from old parent
    tfs_node *old_parent = src->parent;
    tfs_node *detached = NULL;
    rc = dir_remove_child(old_parent, src->name, &detached);
    if (rc != 0 || !detached) { pthread_mutex_unlock(&g_lock); return rc ? rc : -ENOENT; }

    // rename base
    free(detached->name);
    detached->name = strdup(dst_base);
    if (!detached->name) { node_free_recursive(detached); pthread_mutex_unlock(&g_lock); return -ENOMEM; }

    // attach to new parent
    rc = dir_add_child(dst_parent, detached);

    pthread_mutex_unlock(&g_lock);
    return rc;
}

static int tfs_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    (void)fi;
    if (size < 0) return -EINVAL;

    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }
    if (n->kind != TFS_FILE) { pthread_mutex_unlock(&g_lock); return -EISDIR; }

    if ((size_t)size > n->capacity) {
        int rc = file_reserve(n, (size_t)size);
        if (rc != 0) { pthread_mutex_unlock(&g_lock); return rc; }
    }
    if ((off_t)size > n->size) {
        // zero-fill hole
        memset(n->data + n->size, 0, (size_t)size - (size_t)n->size);
    }
    n->size = size;
    touch_mctime(n);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

static int tfs_utimens(const char *path, const struct timespec tv[2], struct fuse_file_info *fi) {
    (void)fi;
    pthread_mutex_lock(&g_lock);
    tfs_node *n = path_resolve(path);
    if (!n) { pthread_mutex_unlock(&g_lock); return -ENOENT; }

    if (tv) {
        n->atime = tv[0];
        n->mtime = tv[1];
        n->ctime = now_timespec(); // update ctime to "metadata changed now"
    } else {
        touch_all(n);
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

// ------------------------- FUSE init/destroy -------------------------

static void *tfs_init(struct fuse_conn_info *conn, struct fuse_config *cfg) {
    (void)conn;
    cfg->kernel_cache = 0;     // keep simple: always go to userspace
    cfg->attr_timeout = 0;
    cfg->entry_timeout = 0;
    cfg->negative_timeout = 0;

    pthread_mutex_lock(&g_lock);
    if (!g_root) {
        uid_t uid = getuid();
        gid_t gid = getgid();
        g_root = node_new("", TFS_DIR, 0755 | S_IFDIR, uid, gid);
    }
    pthread_mutex_unlock(&g_lock);

    return NULL;
}

static void tfs_destroy(void *userdata) {
    (void)userdata;
    pthread_mutex_lock(&g_lock);
    if (g_root) {
        node_free_recursive(g_root);
        g_root = NULL;
    }
    pthread_mutex_unlock(&g_lock);
}

// ------------------------- operations table -------------------------

static const struct fuse_operations tfs_ops = {
    .init       = tfs_init,
    .destroy    = tfs_destroy,
    .getattr    = tfs_getattr,
    .readdir    = tfs_readdir,
    .mkdir      = tfs_mkdir,
    .rmdir      = tfs_rmdir,
    .create     = tfs_create,
    .open       = tfs_open,
    .read       = tfs_read,
    .write      = tfs_write,
    .unlink     = tfs_unlink,
    .rename     = tfs_rename,
    .truncate   = tfs_truncate,
    .utimens    = tfs_utimens,
};

// ------------------------- main -------------------------

int main(int argc, char *argv[]) {
    // Let FUSE parse the common args (e.g., -f, -d, -s).
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);

    // Enforce a mountpoint
    if (argc < 2) {
        fprintf(stderr, "usage: %s <mountpoint> [options]\n", argv[0]);
        return 1;
    }

    int ret = fuse_main(args.argc, args.argv, &tfs_ops, NULL);
    fuse_opt_free_args(&args);
    return ret;
}
