#include "tr_transfer.h"
#include "tailhttp.h"
#include "tr_input.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__) && !defined(RENAME_NOREPLACE)
#include <linux/fs.h>
#endif

#define TR_MAX_PROBED_FOLDERS   64
#define TR_PROBED_TTL_MS        (15ULL * 60ULL * 1000ULL)
#define TR_MAX_DOWNLOADS        64
#define TR_DOWNLOAD_TTL_MS      (30ULL * 60ULL * 1000ULL)
#define TR_TRANSFER_MAX_SEGMENTS 32
#define TR_TRANSFER_MAX_DEPTH    34

typedef struct {
    bool in_use;
    char key[PATH_MAX];
    int active_count;
    uint64_t expires_at_ms;
} probed_folder_t;

typedef struct {
    bool in_use;
    char token[64];
    char path[PATH_MAX];
    char name[256];
    uint64_t expires_at_ms;
} download_entry_t;

struct tr_transfer {
    pthread_mutex_t mu;
    probed_folder_t probed[TR_MAX_PROBED_FOLDERS];
    download_entry_t downloads[TR_MAX_DOWNLOADS];
    char clipboard_dir[PATH_MAX];
};

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static bool random_hex(char *out, size_t bytes_count) {
    uint8_t raw[32];
    if (bytes_count > sizeof(raw)) bytes_count = sizeof(raw);
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < bytes_count) {
            ssize_t r = read(fd, raw + got, bytes_count - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        if (got == bytes_count) {
            static const char hex[] = "0123456789abcdef";
            for (size_t i = 0; i < bytes_count; ++i) {
                out[i * 2]     = hex[raw[i] >> 4];
                out[i * 2 + 1] = hex[raw[i] & 0xF];
            }
            out[bytes_count * 2] = '\0';
            return true;
        }
    }
    /* Fallback if /dev/urandom unavailable */
    uint64_t seed = monotonic_ms() ^ (uint64_t)getpid();
    for (size_t i = 0; i < bytes_count; ++i) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        snprintf(out + i * 2, 3, "%02x", (unsigned)((seed >> 32) & 0xFF));
    }
    out[bytes_count * 2] = '\0';
    return true;
}

static bool has_control_chars(const char *s) {
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7F) return true;
    }
    return false;
}

static bool canonicalize_real_dir(const char *raw_path, char *out, size_t out_cap) {
    if (!raw_path || !raw_path[0] || strlen(raw_path) >= PATH_MAX) return false;
    if (has_control_chars(raw_path)) return false;
    char resolved[PATH_MAX];
    if (!realpath(raw_path, resolved)) return false;
    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    if (strlen(resolved) + 1 > out_cap) return false;
    memcpy(out, resolved, strlen(resolved) + 1);
    return true;
}

static void resolve_user_dir(const char *env_override, const char *subdir, char *out, size_t cap) {
    if (env_override) {
        const char *v = getenv(env_override);
        if (v && v[0] == '/') {
            snprintf(out, cap, "%s", v);
            mkdir(out, 0755);
            return;
        }
    }
    const char *home = getenv("HOME");
    if (home && home[0] == '/') {
        snprintf(out, cap, "%s/%s", home, subdir);
        mkdir(out, 0755);
        return;
    }
    snprintf(out, cap, "/tmp/tailremote-%s-%u", subdir, (unsigned)getuid());
    mkdir(out, 0700);
}

static void sanitize_leaf(const char *raw, char *out, size_t cap) {
    char decoded[512];
    if (!raw || !raw[0] || !tailhttp_percent_decode(raw, decoded, sizeof(decoded))) {
        snprintf(decoded, sizeof(decoded), "%s", (raw && raw[0]) ? raw : "file");
    }
    /* Take last component after '/' or '\\' */
    const char *base = decoded;
    for (const char *p = decoded; *p; ++p) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    size_t len = 0;
    for (const char *p = base; *p && len + 1 < cap; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') {
            out[len++] = '_';
        } else {
            out[len++] = (char)c;
        }
    }
    out[len] = '\0';
    /* Trim leading/trailing spaces */
    size_t start = 0;
    while (out[start] == ' ' || out[start] == '\t') start++;
    if (start > 0) memmove(out, out + start, len - start + 1);
    len = strlen(out);
    while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t')) out[--len] = '\0';

    if (len == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        snprintf(out, cap, "file-%llu", (unsigned long long)time(NULL));
    }
}

static bool sanitize_transfer_id(const char *raw, char *out, size_t cap) {
    if (!raw || !raw[0]) return false;
    size_t len = 0;
    for (const char *p = raw; *p && len + 1 < cap; ++p) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-' || c == '_') {
            out[len++] = (char)c;
        } else {
            return false;
        }
    }
    out[len] = '\0';
    return len > 0 && len <= 64;
}

/* Split and validate a relative path into safe subdirectory segments.
 * Rejects "..", ".", leading '/', control characters, and symlinks along the path. */
static bool ensure_safe_subdirs(const char *root_dir, const char *raw_rel_path,
                                bool include_last_as_dir,
                                char *out_dir, size_t out_dir_cap,
                                char *out_leaf, size_t out_leaf_cap) {
    snprintf(out_dir, out_dir_cap, "%s", root_dir);
    if (out_leaf && out_leaf_cap > 0) out_leaf[0] = '\0';
    if (!raw_rel_path || !raw_rel_path[0]) return true;

    char decoded[1024];
    if (!tailhttp_percent_decode(raw_rel_path, decoded, sizeof(decoded))) return false;
    if (has_control_chars(decoded) || decoded[0] == '/' || decoded[0] == '\\') return false;

    /* Collect segments */
    char *segs[TR_TRANSFER_MAX_SEGMENTS];
    size_t seg_count = 0;
    char *p = decoded;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/' && *p != '\\') p++;
        if (*p) *p++ = '\0';
        if (strcmp(start, ".") == 0 || strcmp(start, "..") == 0 || start[0] == '\0') {
            return false;
        }
        if (seg_count >= TR_TRANSFER_MAX_SEGMENTS) return false;
        segs[seg_count++] = start;
    }
    if (seg_count == 0) return true;

    size_t dir_count = include_last_as_dir ? seg_count : (seg_count - 1);
    if (!include_last_as_dir && out_leaf && out_leaf_cap > 0) {
        sanitize_leaf(segs[seg_count - 1], out_leaf, out_leaf_cap);
    }

    for (size_t i = 0; i < dir_count; ++i) {
        char next[PATH_MAX];
        int n = snprintf(next, sizeof(next), "%s/%s", out_dir, segs[i]);
        if (n <= 0 || (size_t)n >= sizeof(next)) return false;

        struct stat st;
        if (lstat(next, &st) == 0) {
            if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
        } else if (errno == ENOENT) {
            if (mkdir(next, 0755) != 0 && errno != EEXIST) return false;
            if (lstat(next, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
        } else {
            return false;
        }
        snprintf(out_dir, out_dir_cap, "%s", next);
    }
    return true;
}

static void remove_tree_recursive(const char *path, int depth) {
    if (!path || !path[0] || depth > TR_TRANSFER_MAX_DEPTH) return;
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char child[PATH_MAX];
            int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
            if (n > 0 && (size_t)n < sizeof(child)) {
                remove_tree_recursive(child, depth + 1);
            }
        }
        closedir(d);
    }
    rmdir(path);
}

static bool tree_is_active_or_recent(const char *path, time_t now, time_t max_age_sec, int depth) {
    if (!path || !path[0] || depth > TR_TRANSFER_MAX_DEPTH) return true;
    struct stat st;
    if (lstat(path, &st) != 0) return true;
    if (now <= st.st_mtime || (now - st.st_mtime) <= max_age_sec) return true;
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) return false;

    DIR *d = opendir(path);
    if (!d) return true;
    bool active = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (strncmp(ent->d_name, ".tailremote.part.", 17) == 0 ||
            strstr(ent->d_name, ".part") != NULL) {
            active = true;
            break;
        }
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child) ||
            tree_is_active_or_recent(child, now, max_age_sec, depth + 1)) {
            active = true;
            break;
        }
    }
    closedir(d);
    return active;
}

static void prune_old_staged_drops(const char *drops_dir, time_t max_age_sec, const char *skip_name) {
    if (!drops_dir || !drops_dir[0]) return;
    DIR *d = opendir(drops_dir);
    if (!d) return;
    time_t now = time(NULL);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (skip_name && skip_name[0] && strcmp(ent->d_name, skip_name) == 0) continue;
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", drops_dir, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) continue;
        if (!tree_is_active_or_recent(child, now, max_age_sec, 0)) {
            remove_tree_recursive(child, 0);
        }
    }
    closedir(d);
}

static void ensure_drops_staging_dir(char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (home && home[0] == '/') {
        char cache_dir[PATH_MAX];
        char tr_dir[PATH_MAX];
        int n1 = snprintf(cache_dir, sizeof(cache_dir), "%s/.cache", home);
        int n2 = snprintf(tr_dir, sizeof(tr_dir), "%s/.cache/tailremote", home);
        int n3 = snprintf(out, cap, "%s/.cache/tailremote/drops", home);
        if (n1 > 0 && (size_t)n1 < sizeof(cache_dir) &&
            n2 > 0 && (size_t)n2 < sizeof(tr_dir) &&
            n3 > 0 && (size_t)n3 < cap) {
            (void)mkdir(cache_dir, 0755);
            (void)mkdir(tr_dir, 0700);
            if (mkdir(out, 0700) == 0 || errno == EEXIST) {
                return;
            }
        }
    }
    snprintf(out, cap, "/tmp/tailremote-clipboard-%u", (unsigned)getuid());
    (void)mkdir(out, 0700);
}

tr_transfer_t *tr_transfer_create(void) {
    tr_transfer_t *t = (tr_transfer_t *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    pthread_mutex_init(&t->mu, NULL);
    ensure_drops_staging_dir(t->clipboard_dir, sizeof(t->clipboard_dir));
    prune_old_staged_drops(t->clipboard_dir, 600, NULL);
    return t;
}

void tr_transfer_destroy(tr_transfer_t *t) {
    if (!t) return;
    pthread_mutex_destroy(&t->mu);
    free(t);
}

bool tr_transfer_register_probed_folder(tr_transfer_t *t, const char *raw_path) {
    if (!t || !raw_path || !raw_path[0]) return false;
    char canon[PATH_MAX];
    if (!canonicalize_real_dir(raw_path, canon, sizeof(canon))) return false;

    uint64_t now = monotonic_ms();
    uint64_t expiry = now + TR_PROBED_TTL_MS;

    pthread_mutex_lock(&t->mu);
    /* Purge expired inactive entries and check for existing match */
    int free_idx = -1;
    int oldest_inactive_idx = -1;
    uint64_t oldest_expiry = UINT64_MAX;

    for (int i = 0; i < TR_MAX_PROBED_FOLDERS; ++i) {
        probed_folder_t *e = &t->probed[i];
        if (e->in_use && e->active_count <= 0 && e->expires_at_ms <= now) {
            e->in_use = false;
        }
        if (e->in_use) {
            if (strcmp(e->key, canon) == 0) {
                e->expires_at_ms = expiry;
                pthread_mutex_unlock(&t->mu);
                return true;
            }
            if (e->active_count <= 0 && e->expires_at_ms < oldest_expiry) {
                oldest_expiry = e->expires_at_ms;
                oldest_inactive_idx = i;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    int slot = free_idx >= 0 ? free_idx : oldest_inactive_idx;
    if (slot < 0) {
        pthread_mutex_unlock(&t->mu);
        return false;
    }
    probed_folder_t *dst = &t->probed[slot];
    dst->in_use = true;
    snprintf(dst->key, sizeof(dst->key), "%s", canon);
    dst->active_count = 0;
    dst->expires_at_ms = expiry;
    pthread_mutex_unlock(&t->mu);
    return true;
}

void tr_transfer_release_folder_lease(tr_transfer_t *t, const char *lease_key) {
    if (!t || !lease_key || !lease_key[0]) return;
    uint64_t now = monotonic_ms();
    pthread_mutex_lock(&t->mu);
    for (int i = 0; i < TR_MAX_PROBED_FOLDERS; ++i) {
        probed_folder_t *e = &t->probed[i];
        if (e->in_use && strcmp(e->key, lease_key) == 0) {
            if (e->active_count > 0) e->active_count--;
            e->expires_at_ms = now + TR_PROBED_TTL_MS;
            break;
        }
    }
    pthread_mutex_unlock(&t->mu);
}

static bool acquire_probed_folder_lease(tr_transfer_t *t, const char *raw_dest_path,
                                        bool take_lease, char *out_canon, size_t out_cap,
                                        char *out_lease_key, size_t lease_cap,
                                        int *http_status, char *err_out, size_t err_cap) {
    if (!raw_dest_path || !raw_dest_path[0] || strlen(raw_dest_path) > 2048) {
        if (http_status) *http_status = 400;
        if (err_out) snprintf(err_out, err_cap, "Invalid destination folder.");
        return false;
    }
    char decoded[PATH_MAX];
    if (!tailhttp_percent_decode(raw_dest_path, decoded, sizeof(decoded)) ||
        has_control_chars(decoded)) {
        if (http_status) *http_status = 400;
        if (err_out) snprintf(err_out, err_cap, "Invalid destination folder.");
        return false;
    }
    char canon[PATH_MAX];
    if (!canonicalize_real_dir(decoded, canon, sizeof(canon))) {
        if (http_status) *http_status = 400;
        if (err_out) snprintf(err_out, err_cap, "Invalid destination folder.");
        return false;
    }

    uint64_t now = monotonic_ms();
    bool permitted = false;
    pthread_mutex_lock(&t->mu);
    for (int i = 0; i < TR_MAX_PROBED_FOLDERS; ++i) {
        probed_folder_t *e = &t->probed[i];
        if (e->in_use && strcmp(e->key, canon) == 0 &&
            (e->active_count > 0 || e->expires_at_ms > now)) {
            e->expires_at_ms = now + TR_PROBED_TTL_MS;
            if (take_lease) {
                e->active_count++;
                if (out_lease_key && lease_cap > 0) {
                    snprintf(out_lease_key, lease_cap, "%s", e->key);
                }
            }
            permitted = true;
            break;
        }
    }
    pthread_mutex_unlock(&t->mu);

    if (!permitted) {
        if (http_status) *http_status = 403;
        if (err_out) snprintf(err_out, err_cap, "Destination folder is not permitted.");
        return false;
    }
    snprintf(out_canon, out_cap, "%s", canon);
    return true;
}

static int open_temp_upload_file(const char *dir, char *out_temp_path, size_t out_cap) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        char rand_hex[25];
        if (!random_hex(rand_hex, 12)) return -1;
        char tmp[PATH_MAX];
        int n = snprintf(tmp, sizeof(tmp), "%s/.tailremote.part.%s.tmp", dir, rand_hex);
        if (n <= 0 || (size_t)n >= sizeof(tmp) || (size_t)n >= out_cap) return -1;

        int flags = O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        int fd = open(tmp, flags, 0644);
        if (fd >= 0) {
            snprintf(out_temp_path, out_cap, "%s", tmp);
            return fd;
        }
        if (errno != EEXIST) return -1;
    }
    return -1;
}

static bool publish_unique_file(const char *temp_path,
                                const char *dir,
                                const char *leaf,
                                char *out_path, size_t out_path_cap,
                                char *out_leaf, size_t out_leaf_cap) {
    const char *dot = strrchr(leaf, '.');
    char stem[256];
    char ext[64];
    if (dot && dot != leaf && strlen(dot) < sizeof(ext)) {
        size_t slen = (size_t)(dot - leaf);
        if (slen >= sizeof(stem)) slen = sizeof(stem) - 1;
        memcpy(stem, leaf, slen);
        stem[slen] = '\0';
        snprintf(ext, sizeof(ext), "%s", dot);
    } else {
        snprintf(stem, sizeof(stem), "%s", leaf);
        ext[0] = '\0';
    }

    for (int attempt = 0; attempt < 1000; ++attempt) {
        char candidate_leaf[320];
        if (attempt == 0) {
            snprintf(candidate_leaf, sizeof(candidate_leaf), "%s%s", stem, ext);
        } else {
            snprintf(candidate_leaf, sizeof(candidate_leaf), "%s (%d)%s", stem, attempt + 1, ext);
        }
        char full[PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir, candidate_leaf);
        if (n <= 0 || (size_t)n >= sizeof(full) || (size_t)n >= out_path_cap) return false;

#if defined(__linux__) && defined(RENAME_NOREPLACE)
        if (renameat2(AT_FDCWD, temp_path, AT_FDCWD, full, RENAME_NOREPLACE) == 0) {
            snprintf(out_path, out_path_cap, "%s", full);
            snprintf(out_leaf, out_leaf_cap, "%s", candidate_leaf);
            return true;
        }
        if (errno == EEXIST) continue;
        if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return false;
#endif

        if (link(temp_path, full) == 0) {
            if (unlink(temp_path) != 0 && errno != ENOENT) {
                unlink(full);
                return false;
            }
            snprintf(out_path, out_path_cap, "%s", full);
            snprintf(out_leaf, out_leaf_cap, "%s", candidate_leaf);
            return true;
        }
        if (errno == EEXIST) continue;
        return false;
    }
    return false;
}

int tr_transfer_begin_upload(tr_transfer_t *t,
                             const char *raw_filename,
                             const char *destination,
                             const char *raw_rel_path,
                             const char *transfer_id,
                             const char *raw_dest_path,
                             bool is_dir,
                             tr_upload_handle_t *out,
                             int *http_status,
                             char *err_out,
                             size_t err_cap) {
    if (!t || !out) return -1;
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    if (http_status) *http_status = 500;

    const char *dest = (destination && destination[0]) ? destination : "downloads";
    char root_dir[PATH_MAX];
    char tid_clean[64] = {0};

    if (strcmp(dest, "folder") == 0) {
        if (!acquire_probed_folder_lease(t, raw_dest_path, !is_dir,
                                         root_dir, sizeof(root_dir),
                                         out->lease_key, sizeof(out->lease_key),
                                         http_status, err_out, err_cap)) {
            return -1;
        }
    } else if (strcmp(dest, "desktop") == 0) {
        resolve_user_dir("XDG_DESKTOP_DIR", "Desktop", root_dir, sizeof(root_dir));
    } else if (strcmp(dest, "clipboard") == 0) {
        ensure_drops_staging_dir(t->clipboard_dir, sizeof(t->clipboard_dir));
        bool have_tid = sanitize_transfer_id(transfer_id, tid_clean, sizeof(tid_clean));
        prune_old_staged_drops(t->clipboard_dir, 600, have_tid ? tid_clean : NULL);
        if (have_tid) {
            snprintf(root_dir, sizeof(root_dir), "%s/%s", t->clipboard_dir, tid_clean);
            mkdir(root_dir, 0700);
        } else {
            snprintf(root_dir, sizeof(root_dir), "%s", t->clipboard_dir);
        }
    } else {
        resolve_user_dir("XDG_DOWNLOAD_DIR", "Downloads", root_dir, sizeof(root_dir));
    }

    char leaf[256];
    sanitize_leaf(raw_filename, leaf, sizeof(leaf));

    char target_dir[PATH_MAX];
    char rel_leaf[256] = {0};
    if (is_dir) {
        const char *rel = (raw_rel_path && raw_rel_path[0]) ? raw_rel_path : leaf;
        if (!ensure_safe_subdirs(root_dir, rel, true, target_dir, sizeof(target_dir), NULL, 0)) {
            tr_transfer_release_folder_lease(t, out->lease_key);
            out->lease_key[0] = '\0';
            if (http_status) *http_status = 400;
            if (err_out) snprintf(err_out, err_cap, "Invalid relative directory path.");
            return -1;
        }
        snprintf(out->full_path, sizeof(out->full_path), "%s", target_dir);
        snprintf(out->leaf_name, sizeof(out->leaf_name), "%s", leaf);
        if (tid_clean[0]) {
            snprintf(out->rel_path, sizeof(out->rel_path), "%s/%s", tid_clean, rel);
        } else {
            snprintf(out->rel_path, sizeof(out->rel_path), "%s", rel);
        }
        return 0;
    }

    if (!ensure_safe_subdirs(root_dir, raw_rel_path, false,
                             target_dir, sizeof(target_dir),
                             rel_leaf, sizeof(rel_leaf))) {
        tr_transfer_release_folder_lease(t, out->lease_key);
        out->lease_key[0] = '\0';
        if (http_status) *http_status = 400;
        if (err_out) snprintf(err_out, err_cap, "Invalid relative path.");
        return -1;
    }

    const char *final_leaf_req = rel_leaf[0] ? rel_leaf : leaf;
    int fd = open_temp_upload_file(target_dir, out->temp_path, sizeof(out->temp_path));
    if (fd < 0) {
        tr_transfer_release_folder_lease(t, out->lease_key);
        out->lease_key[0] = '\0';
        if (http_status) *http_status = 500;
        if (err_out) snprintf(err_out, err_cap, "Could not create temporary upload file.");
        return -1;
    }
    out->fd = fd;
    snprintf(out->target_dir, sizeof(out->target_dir), "%s", target_dir);
    snprintf(out->requested_leaf, sizeof(out->requested_leaf), "%s", final_leaf_req);
    snprintf(out->tid_clean, sizeof(out->tid_clean), "%s", tid_clean);
    return 0;
}

void tr_transfer_abort_upload(tr_transfer_t *t, tr_upload_handle_t *h) {
    if (!h) return;
    if (h->fd >= 0) {
        close(h->fd);
        h->fd = -1;
    }
    if (h->temp_path[0]) {
        unlink(h->temp_path);
        h->temp_path[0] = '\0';
    }
    if (t && h->lease_key[0]) {
        tr_transfer_release_folder_lease(t, h->lease_key);
        h->lease_key[0] = '\0';
    }
}

int tr_transfer_finish_upload(tr_transfer_t *t, tr_upload_handle_t *h) {
    if (!h) return -1;
    int close_rc = 0;
    if (h->fd >= 0) {
        close_rc = close(h->fd);
        h->fd = -1;
    }
    int rc = 0;
    if (h->temp_path[0]) {
        if (close_rc != 0 ||
            !publish_unique_file(h->temp_path, h->target_dir, h->requested_leaf,
                                 h->full_path, sizeof(h->full_path),
                                 h->leaf_name, sizeof(h->leaf_name))) {
            unlink(h->temp_path);
            rc = -1;
        } else {
            if (h->tid_clean[0]) {
                snprintf(h->rel_path, sizeof(h->rel_path), "%s/%s", h->tid_clean, h->leaf_name);
            } else {
                snprintf(h->rel_path, sizeof(h->rel_path), "%s", h->leaf_name);
            }
        }
        h->temp_path[0] = '\0';
    }
    if (t && h->lease_key[0]) {
        tr_transfer_release_folder_lease(t, h->lease_key);
        h->lease_key[0] = '\0';
    }
    return rc;
}

bool tr_transfer_register_download(tr_transfer_t *t, const char *filepath,
                                   const char *display_name,
                                   char *token_out, size_t token_cap) {
    if (!t || !filepath || !token_out || token_cap < 33) return false;
    char resolved[PATH_MAX];
    if (!realpath(filepath, resolved)) return false;
    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) return false;

    char tok[33];
    if (!random_hex(tok, 16)) return false;
    uint64_t now = monotonic_ms();

    pthread_mutex_lock(&t->mu);
    int slot = -1;
    int oldest = 0;
    uint64_t oldest_exp = UINT64_MAX;
    for (int i = 0; i < TR_MAX_DOWNLOADS; ++i) {
        if (t->downloads[i].in_use && t->downloads[i].expires_at_ms <= now) {
            t->downloads[i].in_use = false;
        }
        if (!t->downloads[i].in_use && slot < 0) {
            slot = i;
        } else if (t->downloads[i].in_use && t->downloads[i].expires_at_ms < oldest_exp) {
            oldest_exp = t->downloads[i].expires_at_ms;
            oldest = i;
        }
    }
    if (slot < 0) slot = oldest;
    download_entry_t *e = &t->downloads[slot];
    e->in_use = true;
    snprintf(e->token, sizeof(e->token), "%s", tok);
    snprintf(e->path, sizeof(e->path), "%s", resolved);
    snprintf(e->name, sizeof(e->name), "%s",
             (display_name && display_name[0]) ? display_name : "download");
    e->expires_at_ms = now + TR_DOWNLOAD_TTL_MS;
    pthread_mutex_unlock(&t->mu);

    snprintf(token_out, token_cap, "%s", tok);
    return true;
}

bool tr_transfer_lookup_download(tr_transfer_t *t, const char *token,
                                 char *path_out, size_t path_cap,
                                 char *name_out, size_t name_cap) {
    if (!t || !token || !token[0]) return false;
    uint64_t now = monotonic_ms();
    bool found = false;
    pthread_mutex_lock(&t->mu);
    for (int i = 0; i < TR_MAX_DOWNLOADS; ++i) {
        download_entry_t *e = &t->downloads[i];
        if (e->in_use && e->expires_at_ms > now && tailhttp_const_time_eq(e->token, token)) {
            if (path_out && path_cap > 0) snprintf(path_out, path_cap, "%s", e->path);
            if (name_out && name_cap > 0) snprintf(name_out, name_cap, "%s", e->name);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&t->mu);
    return found;
}

char *tr_transfer_clipboard_get_text(tr_transfer_t *t) {
    (void)t;
    char mime[128] = {0};
    uint8_t *data = NULL;
    size_t len = 0;
    if (tr_clipboard_read(mime, sizeof(mime), &data, &len) != 0 || !data) {
        free(data);
        return strdup("");
    }
    char *out = (char *)malloc(len + 1);
    if (!out) {
        free(data);
        return strdup("");
    }
    memcpy(out, data, len);
    out[len] = '\0';
    free(data);
    return out;
}

int tr_transfer_clipboard_set_text(tr_transfer_t *t, const char *text, size_t len) {
    (void)t;
    if (!text) return -1;
    return tr_clipboard_write("text/plain;charset=utf-8", (const uint8_t *)text, len);
}

int tr_transfer_clipboard_set_html(tr_transfer_t *t, const char *html, size_t html_len,
                                   const char *fallback_text, size_t text_len) {
    (void)t;
    if (!html) return -1;
    if (tr_clipboard_write("text/html", (const uint8_t *)html, html_len) == 0) {
        return 0;
    }
    if (fallback_text && text_len > 0) {
        return tr_clipboard_write("text/plain;charset=utf-8",
                                  (const uint8_t *)fallback_text, text_len);
    }
    return -1;
}

int tr_transfer_build_uri_list(tr_transfer_t *t, const char *const *rel_paths, size_t count,
                               char **uris_out, size_t *len_out,
                               char *err_out, size_t err_cap) {
    if (uris_out) *uris_out = NULL;
    if (len_out) *len_out = 0;
    if (!t || !rel_paths || count == 0 || !uris_out || !len_out) {
        if (err_out) snprintf(err_out, err_cap, "No clipboard files specified.");
        return -1;
    }
    char root_real[PATH_MAX];
    if (!realpath(t->clipboard_dir, root_real)) {
        if (err_out) snprintf(err_out, err_cap, "Clipboard staging directory unavailable.");
        return -1;
    }
    size_t root_len = strlen(root_real);

    /* Build RFC 2483 text/uri-list */
    size_t cap = 4096;
    size_t len = 0;
    char *uris = (char *)malloc(cap);
    if (!uris) return -1;
    uris[0] = '\0';

    for (size_t i = 0; i < count; ++i) {
        const char *rp = rel_paths[i];
        if (!rp || !rp[0] || strstr(rp, "..") != NULL || rp[0] == '/') continue;
        char candidate[PATH_MAX];
        snprintf(candidate, sizeof(candidate), "%s/%s", root_real, rp);
        char resolved[PATH_MAX];
        if (!realpath(candidate, resolved)) continue;
        if (strncmp(resolved, root_real, root_len) != 0 || resolved[root_len] != '/') continue;

        /* Percent-encode path into file:// URI */
        size_t need = 7 + strlen(resolved) * 3 + 3;
        if (len + need > cap) {
            size_t ncap = (len + need) * 2;
            char *nb = (char *)realloc(uris, ncap);
            if (!nb) {
                free(uris);
                return -1;
            }
            uris = nb;
            cap = ncap;
        }
        memcpy(uris + len, "file://", 7);
        len += 7;
        for (const char *p = resolved; *p; ++p) {
            unsigned char c = (unsigned char)*p;
            if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
                uris[len++] = (char)c;
            } else {
                len += (size_t)snprintf(uris + len, 4, "%%%02X", (unsigned)c);
            }
        }
        uris[len++] = '\r';
        uris[len++] = '\n';
        uris[len] = '\0';
    }

    if (len == 0) {
        free(uris);
        if (err_out) snprintf(err_out, err_cap, "No valid clipboard files found.");
        return -1;
    }

    *uris_out = uris;
    *len_out = len;
    return 0;
}

int tr_transfer_clipboard_set_files(tr_transfer_t *t, const char *const *rel_paths, size_t count,
                                    char *err_out, size_t err_cap) {
    char *uris = NULL;
    size_t len = 0;
    if (tr_transfer_build_uri_list(t, rel_paths, count, &uris, &len, err_out, err_cap) != 0) {
        return -1;
    }
    int rc = tr_clipboard_write("text/uri-list", (const uint8_t *)uris, len);
    free(uris);
    if (rc != 0 && err_out) {
        snprintf(err_out, err_cap, "Clipboard write failed.");
    }
    return rc;
}

static bool copy_and_publish_unique_file(const char *src_path,
                                           const char *dst_dir,
                                           const char *leaf,
                                           char *out_path, size_t out_path_cap,
                                           char *out_leaf, size_t out_leaf_cap) {
    int in_fd = open(src_path, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) return false;

    char tmp_path[PATH_MAX];
    int out_fd = open_temp_upload_file(dst_dir, tmp_path, sizeof(tmp_path));
    if (out_fd < 0) {
        close(in_fd);
        return false;
    }

    uint8_t buf[65536];
    bool ok = true;
    for (;;) {
        ssize_t r = read(in_fd, buf, sizeof(buf));
        if (r == 0) break;
        if (r < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(out_fd, buf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (!ok) break;
    }

    int close_rc = close(out_fd);
    close(in_fd);
    if (!ok || close_rc != 0 ||
        !publish_unique_file(tmp_path, dst_dir, leaf, out_path, out_path_cap,
                             out_leaf, out_leaf_cap)) {
        unlink(tmp_path);
        return false;
    }
    unlink(src_path);
    return true;
}

static bool copy_dir_tree_contents(const char *src_dir, const char *dst_dir, int depth) {
    if (!src_dir || !dst_dir || depth > TR_TRANSFER_MAX_DEPTH) return false;
    DIR *d = opendir(src_dir);
    if (!d) return false;

    bool ok = true;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char src_child[PATH_MAX];
        char dst_child[PATH_MAX];
        int n1 = snprintf(src_child, sizeof(src_child), "%s/%s", src_dir, ent->d_name);
        int n2 = snprintf(dst_child, sizeof(dst_child), "%s/%s", dst_dir, ent->d_name);
        if (n1 <= 0 || (size_t)n1 >= sizeof(src_child) ||
            n2 <= 0 || (size_t)n2 >= sizeof(dst_child)) {
            ok = false;
            break;
        }
        struct stat st;
        if (lstat(src_child, &st) != 0) {
            ok = false;
            break;
        }
        if (S_ISLNK(st.st_mode)) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (mkdir(dst_child, 0755) != 0 ||
                !copy_dir_tree_contents(src_child, dst_child, depth + 1)) {
                ok = false;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            int in_fd = open(src_child, O_RDONLY | O_CLOEXEC);
            if (in_fd < 0) {
                ok = false;
                break;
            }
            int out_fd = open(dst_child, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
            if (out_fd < 0) {
                close(in_fd);
                ok = false;
                break;
            }
            uint8_t buf[65536];
            for (;;) {
                ssize_t r = read(in_fd, buf, sizeof(buf));
                if (r == 0) break;
                if (r < 0) {
                    if (errno == EINTR) continue;
                    ok = false;
                    break;
                }
                size_t off = 0;
                while (off < (size_t)r) {
                    ssize_t w = write(out_fd, buf + off, (size_t)r - off);
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        ok = false;
                        break;
                    }
                    off += (size_t)w;
                }
                if (!ok) break;
            }
            int close_rc = close(out_fd);
            close(in_fd);
            if (!ok || close_rc != 0) {
                ok = false;
                break;
            }
        }
    }
    closedir(d);
    return ok;
}

static bool copy_and_publish_unique_dir(const char *src_dir, const char *dst_parent,
                                        const char *leaf) {
    for (int attempt = 0; attempt < 1000; ++attempt) {
        char cand[320];
        if (attempt == 0) {
            snprintf(cand, sizeof(cand), "%s", leaf);
        } else {
            snprintf(cand, sizeof(cand), "%s (%d)", leaf, attempt + 1);
        }
        char dst_path[PATH_MAX];
        int n = snprintf(dst_path, sizeof(dst_path), "%s/%s", dst_parent, cand);
        if (n <= 0 || (size_t)n >= sizeof(dst_path)) return false;

        if (mkdir(dst_path, 0755) == 0) {
            if (!copy_dir_tree_contents(src_dir, dst_path, 0)) {
                remove_tree_recursive(dst_path, 0);
                return false;
            }
            remove_tree_recursive(src_dir, 0);
            return true;
        }
        if (errno != EEXIST) return false;
    }
    return false;
}

int tr_transfer_move_staged_to_downloads(tr_transfer_t *t, const char *const *rel_paths, size_t count) {
    if (!t || !rel_paths || count == 0) return 0;
    char root_real[PATH_MAX];
    if (!realpath(t->clipboard_dir, root_real)) return 0;
    size_t root_len = strlen(root_real);

    char dl_dir[PATH_MAX];
    resolve_user_dir("XDG_DOWNLOAD_DIR", "Downloads", dl_dir, sizeof(dl_dir));

    int moved = 0;
    for (size_t i = 0; i < count; ++i) {
        const char *rp = rel_paths[i];
        if (!rp || !rp[0] || strstr(rp, "..") != NULL || rp[0] == '/') continue;
        char candidate[PATH_MAX];
        snprintf(candidate, sizeof(candidate), "%s/%s", root_real, rp);
        char resolved[PATH_MAX];
        if (!realpath(candidate, resolved)) continue;
        if (strncmp(resolved, root_real, root_len) != 0 || resolved[root_len] != '/') continue;

        const char *slash = strrchr(resolved, '/');
        const char *leaf = (slash && slash[1]) ? (slash + 1) : "file";
        char out_path[PATH_MAX];
        char out_leaf[256];
        if (publish_unique_file(resolved, dl_dir, leaf, out_path, sizeof(out_path),
                                out_leaf, sizeof(out_leaf))) {
            moved++;
        } else if (errno == EXDEV) {
            struct stat st;
            if (lstat(resolved, &st) == 0 && S_ISDIR(st.st_mode)) {
                if (copy_and_publish_unique_dir(resolved, dl_dir, leaf)) {
                    moved++;
                }
            } else if (copy_and_publish_unique_file(resolved, dl_dir, leaf, out_path,
                                                    sizeof(out_path), out_leaf, sizeof(out_leaf))) {
                moved++;
            }
        }
    }
    return moved;
}
