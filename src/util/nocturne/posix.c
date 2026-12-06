/*
 * SPDX-FileCopyrightText: Nocturne contributors
 *
 * Distributed with libgit2 under the GNU GPL v2 with a Linking Exception.
 * For full terms see the included COPYING file.
 */

#include "git2_util.h"

#ifdef GIT_NOCTURNE

#include "posix.h"
#include "fs_path.h"
#include "futils.h"
#include <nocturne/core/command.h>

#define GIT_NOCTURNE_NODE_GENERAL "node_general"

struct open_file {
	n_handle handle; /* 0 は空き */
	int flags;
	uint64_t position;
};

static struct open_file *files;
static size_t files_capacity;
static size_t files_free = SIZE_MAX;
static mtx_t files_lock;

static mtx_t cwd_lock;
static bool cwd_initialized;
static char cwd_path[GIT_PATH_MAX];

static n_text make_text(const char *s, size_t n)
{
	n_text t = { (const uint8_t *)s, (uint64_t)n };
	return t;
}

static n_text make_cstr(const char *s)
{
	return make_text(s, strlen(s));
}

static n_result store_io(n_handle h, uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t *info)
{
	struct n_io_sqe sqe = {
		.op = op,
		.handle = h,
		.key = 0,
		.flags = 0,
		.args = { a0, a1, a2, a3 },
	};
	return n_io_call(&sqe, info);
}

static void split_wall_ns(int64_t ns, int64_t *sec, int64_t *nsec)
{
	int64_t s = ns / 1000000000LL;
	int64_t r = ns % 1000000000LL;
	if (r < 0) {
		s--;
		r += 1000000000LL;
	}
	*sec = s;
	*nsec = r;
}

static bool is_drive_path(const char *p, size_t n)
{
	return n >= 3 && ((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':' && (p[2] == '\\' || p[2] == '/');
}

static bool ascii_ieq(const char *a, const char *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned char ca = (unsigned char)a[i];
		unsigned char cb = (unsigned char)b[i];
		if (ca >= 'A' && ca <= 'Z') ca += 32;
		if (cb >= 'A' && cb <= 'Z') cb += 32;
		if (ca != cb) return false;
	}
	return true;
}

n_result git_nocturne_query_path(n_handle h, char *buf, size_t cap, size_t *out_len)
{
	uint64_t words[512];
	struct n_frame *frame = (struct n_frame *)words;
	n_result r;

	if (!h)
		return -N_ERR_INVALID;
	r = n_handle_query(h, make_cstr(N_STORE_QUERY_PATH), frame, sizeof(words));
	if (r < 0)
		return r;
	if (!n_frame_fits(frame, sizeof(words)) || !n_frame_is(frame, N_STORE_PATH_SCHEMA) ||
	    frame->payload_bytes < sizeof(struct n_store_path))
		return -N_ERR_CORRUPT;
	const struct n_store_path *sp = (const struct n_store_path *)n_frame_payload(frame);
	if (!n_frame_slice_fits(frame, sp->path, 1))
		return -N_ERR_CORRUPT;
	n_text t = n_frame_text(frame, sp->path);
	if (t.byte_len >= cap)
		return -N_ERR_TOO_LARGE;
	if (t.byte_len)
		memcpy(buf, t.utf8_ptr, (size_t)t.byte_len);
	buf[t.byte_len] = '\0';
	if (out_len)
		*out_len = (size_t)t.byte_len;
	return 0;
}

static n_result query_handle_entry(n_handle h, struct git_nocturne_entry *entry)
{
	uint64_t words[256];
	struct n_frame *frame = (struct n_frame *)words;
	n_result r = n_handle_query(h, make_cstr(N_STORE_QUERY_INFO), frame, sizeof(words));
	if (r < 0)
		return r;
	if (!n_frame_fits(frame, sizeof(words)) || !n_frame_is(frame, N_STORE_INFO_SCHEMA) ||
	    frame->payload_bytes < sizeof(struct n_store_info))
		return -N_ERR_CORRUPT;
	const struct n_store_info *info = (const struct n_store_info *)n_frame_payload(frame);
	memset(entry, 0, sizeof(*entry));
	entry->id = info->node_id;
	entry->size = info->size;
	split_wall_ns(info->modified, &entry->modified_sec, &entry->modified_nsec);
	entry->is_dir = true;
	if (n_frame_slice_fits(frame, info->type, 1)) {
		n_text ty = n_frame_text(frame, info->type);
		if (ty.byte_len == sizeof(N_TYPE_FILE) - 1 &&
		    memcmp(ty.utf8_ptr, N_TYPE_FILE, sizeof(N_TYPE_FILE) - 1) == 0)
			entry->is_dir = false;
	}
	if (n_frame_slice_fits(frame, info->name, 1)) {
		n_text nm = n_frame_text(frame, info->name);
		size_t copy = (size_t)nm.byte_len;
		if (copy >= sizeof(entry->name))
			copy = sizeof(entry->name) - 1;
		if (copy)
			memcpy(entry->name, nm.utf8_ptr, copy);
		entry->name[copy] = '\0';
	}
	return 0;
}

static size_t normalize_path(const char *raw, size_t raw_len, char *out, size_t cap)
{
	size_t pos = 0, prefix_len = 0, nseg = 0, out_len;
	const char *seg_ptr[512];
	size_t seg_len[512];

	if (is_drive_path(raw, raw_len)) {
		if (cap < 4)
			return 0;
		out[0] = raw[0];
		out[1] = ':';
		out[2] = '\\';
		prefix_len = 3;
		pos = 3;
	}
	while (pos < raw_len) {
		while (pos < raw_len && (raw[pos] == '\\' || raw[pos] == '/'))
			pos++;
		if (pos >= raw_len)
			break;
		size_t start = pos;
		while (pos < raw_len && raw[pos] != '\\' && raw[pos] != '/')
			pos++;
		size_t len = pos - start;
		if (len == 1 && raw[start] == '.')
			continue;
		if (len == 2 && raw[start] == '.' && raw[start + 1] == '.') {
			if (nseg > 0)
				nseg--;
			continue;
		}
		if (nseg < 512) {
			seg_ptr[nseg] = raw + start;
			seg_len[nseg] = len;
			nseg++;
		}
	}
	out_len = prefix_len;
	for (size_t i = 0; i < nseg; i++) {
		if (i > 0) {
			if (out_len + 1 >= cap)
				return 0;
			out[out_len++] = '\\';
		}
		if (out_len + seg_len[i] >= cap)
			return 0;
		memcpy(out + out_len, seg_ptr[i], seg_len[i]);
		out_len += seg_len[i];
	}
	if (out_len < cap)
		out[out_len] = '\0';
	return out_len;
}

static void ensure_cwd_locked(void)
{
	if (cwd_initialized)
		return;
	cwd_initialized = true;
	const struct n_startup_frame *sf = n_process_startup();
	if (!sf)
		return;
	if (sf->frame && n_frame_fits(sf->frame, sf->frame_bytes) &&
	    n_frame_is(sf->frame, N_COMMAND_START_SCHEMA) &&
	    sf->frame->payload_bytes >= sizeof(struct n_command_start)) {
		const struct n_command_start *cs = (const struct n_command_start *)n_frame_payload(sf->frame);
		if (n_frame_slice_fits(sf->frame, cs->cwd_path, 1) && cs->cwd_path.count > 0) {
			n_text t = n_frame_text(sf->frame, cs->cwd_path);
			if (t.byte_len < sizeof(cwd_path)) {
				normalize_path((const char *)t.utf8_ptr, (size_t)t.byte_len, cwd_path, sizeof(cwd_path));
				if (cwd_path[0])
					return;
			}
		}
		if (cs->cwd && cs->cwd <= sf->handle_count && sf->handles) {
			if (git_nocturne_query_path(sf->handles[cs->cwd - 1], cwd_path, sizeof(cwd_path), NULL) >= 0 && cwd_path[0])
				return;
		}
	}
	if (sf->program)
		git_nocturne_query_path(sf->program, cwd_path, sizeof(cwd_path), NULL);
}

static int complete(const char *path, char out[GIT_PATH_MAX])
{
	size_t plen = strlen(path);
	if (plen == 0) {
		errno = ENOENT;
		return -1;
	}
	if (is_drive_path(path, plen)) {
		if (normalize_path(path, plen, out, GIT_PATH_MAX) == 0) {
			errno = ENAMETOOLONG;
			return -1;
		}
		return 0;
	}
	char base[GIT_PATH_MAX];
	mtx_lock(&cwd_lock);
	ensure_cwd_locked();
	size_t blen = strlen(cwd_path);
	memcpy(base, cwd_path, blen + 1);
	mtx_unlock(&cwd_lock);

	if (blen == 0) {
		if (normalize_path(path, plen, out, GIT_PATH_MAX) == 0) {
			errno = ENAMETOOLONG;
			return -1;
		}
		return 0;
	}
	char combined[GIT_PATH_MAX];
	if (blen + 1 + plen >= sizeof(combined)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memcpy(combined, base, blen);
	size_t clen = blen;
	if (clen > 0 && combined[clen - 1] != '\\')
		combined[clen++] = '\\';
	memcpy(combined + clen, path, plen);
	clen += plen;
	combined[clen] = '\0';
	if (normalize_path(combined, clen, out, GIT_PATH_MAX) == 0) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

static int64_t path_below(const char *base, size_t blen, const char *full, size_t flen)
{
	while (blen > 3 && base[blen - 1] == '\\')
		blen--;
	if (blen == 3 && is_drive_path(base, blen)) {
		if (!is_drive_path(full, flen) || !ascii_ieq(base, full, 1))
			return -1;
		return 3;
	}
	if (flen < blen || !ascii_ieq(base, full, blen))
		return -1;
	if (flen == blen)
		return (int64_t)flen;
	if (full[blen] == '\\')
		return (int64_t)(blen + 1);
	return -1;
}

static n_result resolve_base(const char *full, size_t flen, n_handle *out_base, const char **out_rest)
{
	const struct n_startup_frame *sf = n_process_startup();
	if (!sf)
		return -N_ERR_NOT_FOUND;
	n_handle fixed[2] = { sf->program, sf->system };
	uint64_t total = 2 + sf->handle_count;
	n_handle best = 0;
	size_t best_len = 0;
	int64_t best_at = -1;
	char hbuf[GIT_PATH_MAX], hnorm[GIT_PATH_MAX];
	for (uint64_t k = 0; k < total; k++) {
		n_handle h = k < 2 ? fixed[k] : (sf->handles ? sf->handles[k - 2] : 0);
		size_t hlen = 0, nlen;
		int64_t at;
		if (!h)
			continue;
		if (git_nocturne_query_path(h, hbuf, sizeof(hbuf), &hlen) < 0 || hlen == 0)
			continue;
		nlen = normalize_path(hbuf, hlen, hnorm, sizeof(hnorm));
		if (nlen == 0)
			continue;
		at = path_below(hnorm, nlen, full, flen);
		if (at >= 0 && (!best || nlen > best_len)) {
			best = h;
			best_len = nlen;
			best_at = at;
		}
	}
	if (!best)
		return -N_ERR_NOT_FOUND;
	*out_base = best;
	*out_rest = full + best_at;
	return 0;
}

static n_result open_parent(const char *full, size_t flen, uint64_t access,
                            n_handle *out_parent, const char **out_leaf, size_t *out_leaf_len)
{
	const char *sep = NULL;
	for (size_t i = 0; i < flen; i++) {
		if (full[i] == '\\')
			sep = full + i;
	}
	if (!sep || sep[1] == '\0')
		return -N_ERR_INVALID;
	*out_leaf = sep + 1;
	*out_leaf_len = (size_t)((full + flen) - (sep + 1));
	size_t plen = (size_t)(sep - full);
	if (plen == 2 && full[1] == ':')
		plen = 3;

	n_handle base = 0;
	const char *rest = NULL;
	n_result r = resolve_base(full, plen, &base, &rest);
	if (r < 0)
		return r;
	size_t rlen = (size_t)((full + plen) - rest);
	if (rlen == 0)
		return n_handle_duplicate(base, access, out_parent);
	return n_handle_open(base, make_text(rest, rlen), access, NULL, out_parent);
}

n_result git_nocturne_open_path(const char *path, uint64_t access, uint64_t open_flags,
                                const char *create_type, n_handle *out)
{
	char full[GIT_PATH_MAX];
	if (complete(path, full) < 0)
		return -(n_result)errno;
	size_t flen = strlen(full);

	if (open_flags != 0) {
		n_handle parent = 0;
		const char *leaf = NULL;
		size_t leaf_len = 0;
		n_result r = open_parent(full, flen, N_STORE_ACCESS_WRITE | N_STORE_ACCESS_READ,
		                         &parent, &leaf, &leaf_len);
		if (r < 0)
			return r;
		struct n_frame_build b = { 0 };
		struct n_store_open *so = (struct n_store_open *)n_frame_build_begin(&b, sizeof(*so), 64);
		if (!so) {
			n_handle_close(parent);
			return -N_ERR_NO_MEMORY;
		}
		so->flags = open_flags;
		so->type = n_frame_build_text(&b, make_cstr(create_type ? create_type : N_TYPE_FILE));
		struct n_frame *req = NULL;
		uint64_t req_bytes = 0;
		r = n_frame_build_end(&b, N_STORE_OPEN_SCHEMA, NULL, 0, &req, &req_bytes);
		if (r >= 0) {
			struct n_frames frames = { .params = req, .params_bytes = req_bytes };
			r = n_handle_open(parent, make_text(leaf, leaf_len), access, &frames, out);
			n_free(req);
		}
		n_handle_close(parent);
		return r;
	}

	n_handle base = 0;
	const char *rest = NULL;
	n_result r = resolve_base(full, flen, &base, &rest);
	if (r < 0)
		return r;
	if (*rest == '\0')
		return n_handle_duplicate(base, access, out);
	return n_handle_open(base, make_cstr(rest), access, NULL, out);
}

int git_nocturne_failed(n_result result)
{
	errno = (int)(result < 0 ? -result : result);
	return -1;
}

const char *git_nocturne_result_text(n_result result, char *buf, size_t size)
{
	n_result length = n_result_text(result, (uint8_t *)buf, size - 1);

	buf[length < 0 ? 0 : (size_t)length < size - 1 ? (size_t)length : size - 1] = '\0';
	return buf;
}

static git_file file_add(n_handle handle, int flags)
{
	size_t at;

	mtx_lock(&files_lock);
	if (files_free == SIZE_MAX) {
		size_t capacity = files_capacity ? files_capacity * 2 : 64, i;
		struct open_file *grown;

		if (capacity > INT_MAX ||
		    !(grown = git__reallocarray(files, capacity, sizeof(*grown)))) {
			mtx_unlock(&files_lock);
			n_handle_close(handle);
			errno = ENOMEM;
			return -1;
		}
		for (i = files_capacity; i < capacity; i++) {
			grown[i].handle = 0;
			grown[i].position = i + 1 < capacity ? i + 1 : SIZE_MAX;
		}
		files_free = files_capacity;
		files = grown;
		files_capacity = capacity;
	}
	at = files_free;
	files_free = (size_t)files[at].position;
	files[at].handle = handle;
	files[at].flags = flags;
	files[at].position = 0;
	mtx_unlock(&files_lock);
	return (git_file)at;
}

static int file_get(git_file fd, struct open_file *out)
{
	int result = 0;

	mtx_lock(&files_lock);
	if (fd < 0 || (size_t)fd >= files_capacity || files[fd].handle == 0) {
		errno = EBADF;
		result = -1;
	} else {
		*out = files[fd];
	}
	mtx_unlock(&files_lock);
	return result;
}

static void file_set_position(git_file fd, n_handle handle, uint64_t position)
{
	mtx_lock(&files_lock);
	if ((size_t)fd < files_capacity && files[fd].handle == handle)
		files[fd].position = position;
	mtx_unlock(&files_lock);
}

bool git_nocturne_reads_only(git_file fd)
{
	struct open_file file;
	return file_get(fd, &file) == 0 && (file.flags & O_ACCMODE) == O_RDONLY;
}

n_handle git_nocturne_handle(git_file fd)
{
	struct open_file file;
	return file_get(fd, &file) < 0 ? 0 : file.handle;
}

int git_nocturne_entry_info(const char *full, struct git_nocturne_entry *entry)
{
	n_handle h = 0;
	n_result r = git_nocturne_open_path(full, N_STORE_ACCESS_READ, 0, NULL, &h);
	if (r < 0)
		return git_nocturne_failed(r);
	r = query_handle_entry(h, entry);
	n_handle_close(h);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

n_result git_nocturne_folder_list(const char *full, struct git_nocturne_entry **entries)
{
	n_handle dir = 0;
	n_result r = git_nocturne_open_path(full, N_STORE_ACCESS_READ, 0, NULL, &dir);
	*entries = NULL;
	if (r < 0)
		return r;

	const uint64_t buf_bytes = 65536;
	void *mem = NULL;
	r = n_alloc(buf_bytes, 0, &mem);
	if (r < 0) {
		n_handle_close(dir);
		return r;
	}

	struct git_nocturne_entry *list = NULL;
	size_t count = 0, cap = 0;
	char after[256] = { 0 };
	size_t after_len = 0;
	uint64_t more = 1;

	while (more != 0) {
		more = 0;
		r = store_io(dir, N_STORE_LIST, (uint64_t)after, (uint64_t)after_len,
		             (uint64_t)mem, buf_bytes, &more);
		if (r < 0)
			break;
		uint64_t batch = (uint64_t)r;
		if (batch == 0)
			break;
		const struct n_frame *frame = (const struct n_frame *)mem;
		if (!n_frame_fits(frame, buf_bytes) || !n_frame_is(frame, N_STORE_LIST_SCHEMA) ||
		    frame->payload_bytes < batch * sizeof(struct n_store_child)) {
			r = -N_ERR_CORRUPT;
			break;
		}
		const struct n_store_child *ch = (const struct n_store_child *)n_frame_payload(frame);
		if (count + (size_t)batch > cap) {
			size_t new_cap = cap ? cap * 2 : 64;
			while (new_cap < count + (size_t)batch)
				new_cap *= 2;
			struct git_nocturne_entry *grown = git__reallocarray(list, new_cap, sizeof(*grown));
			if (!grown) {
				r = -N_ERR_NO_MEMORY;
				break;
			}
			list = grown;
			cap = new_cap;
		}
		for (uint64_t i = 0; i < batch; i++) {
			if (!n_frame_slice_fits(frame, ch[i].name, 1) ||
			    !n_frame_slice_fits(frame, ch[i].type, 1)) {
				r = -N_ERR_CORRUPT;
				break;
			}
			n_text nm = n_frame_text(frame, ch[i].name);
			n_text ty = n_frame_text(frame, ch[i].type);
			struct git_nocturne_entry *e = &list[count++];
			memset(e, 0, sizeof(*e));
			size_t ncopy = (size_t)nm.byte_len;
			if (ncopy >= sizeof(e->name))
				ncopy = sizeof(e->name) - 1;
			if (ncopy)
				memcpy(e->name, nm.utf8_ptr, ncopy);
			e->name[ncopy] = '\0';
			e->id = ch[i].node_id;
			e->size = ch[i].size;
			split_wall_ns(ch[i].modified, &e->modified_sec, &e->modified_nsec);
			e->is_dir = !(ty.byte_len == sizeof(N_TYPE_FILE) - 1 &&
			              memcmp(ty.utf8_ptr, N_TYPE_FILE, sizeof(N_TYPE_FILE) - 1) == 0);
			memcpy(after, e->name, ncopy + 1);
			after_len = ncopy;
		}
		if (r < 0)
			break;
	}

	n_free(mem);
	n_handle_close(dir);
	if (r < 0) {
		git__free(list);
		return r;
	}
	*entries = list;
	return (n_result)count;
}

static void entry_stat(const struct git_nocturne_entry *entry, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_dev = 1;
	st->st_ino = entry->id;
	st->st_mode = entry->is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
	st->st_nlink = 1;
	st->st_uid = 0;
	st->st_size = (int64_t)entry->size;
	st->st_mtim.tv_sec = entry->modified_sec;
	st->st_mtim.tv_nsec = entry->modified_nsec;
	st->st_atim = st->st_mtim;
	st->st_ctim = st->st_mtim;
}

static n_result open_document(const char *path, int flags, n_handle *out)
{
	uint64_t access = (flags & O_ACCMODE) == O_RDONLY
		? N_STORE_ACCESS_READ
		: (N_STORE_ACCESS_READ | N_STORE_ACCESS_WRITE);
	uint64_t open_flags = 0;
	n_result r;

	if ((flags & O_CREAT) && (flags & O_EXCL)) {
		open_flags = N_STORE_OPEN_CREATE | N_STORE_OPEN_NEW;
	} else if (flags & O_CREAT) {
		open_flags = N_STORE_OPEN_CREATE;
	}
	r = git_nocturne_open_path(path, access, open_flags, N_TYPE_FILE, out);
	if (r >= 0 && (flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY) {
		r = store_io(*out, N_STORE_SET_SIZE, 0, 0, 0, 0, NULL);
		if (r < 0) {
			n_handle_close(*out);
			*out = 0;
		}
	}
	return r;
}

int p_open(const char *path, int flags, ...)
{
	char full[GIT_PATH_MAX];
	n_handle h = 0;
	n_result r;

	if (complete(path, full) < 0)
		return -1;
	if ((r = open_document(full, flags, &h)) < 0)
		return git_nocturne_failed(r);
	return file_add(h, flags);
}

int p_creat(const char *path, mode_t mode)
{
	return p_open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int p_close(git_file fd)
{
	n_handle handle;
	n_result r;

	mtx_lock(&files_lock);
	if (fd < 0 || (size_t)fd >= files_capacity || files[fd].handle == 0) {
		mtx_unlock(&files_lock);
		errno = EBADF;
		return -1;
	}
	handle = files[fd].handle;
	files[fd].handle = 0;
	files[fd].position = files_free;
	files_free = (size_t)fd;
	mtx_unlock(&files_lock);

	r = n_handle_close(handle);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

ssize_t p_pread(git_file fd, void *data, size_t size, off64_t offset)
{
	struct open_file file;
	size_t done = 0;

	if (offset < 0 || !git__is_ssizet(size)) {
		errno = EINVAL;
		return -1;
	}
	if (file_get(fd, &file) < 0)
		return -1;
	while (done < size) {
		n_result r = store_io(file.handle, N_STORE_READ, (uint64_t)offset + done,
			(uint64_t)((uint8_t *)data + done), size - done, 0, NULL);
		if (r < 0)
			return git_nocturne_failed(r);
		if (!r)
			break;
		done += (size_t)r;
	}
	return (ssize_t)done;
}

ssize_t p_pwrite(git_file fd, const void *data, size_t size, off64_t offset)
{
	struct open_file file;
	size_t done = 0;

	if (offset < 0 || !git__is_ssizet(size)) {
		errno = EINVAL;
		return -1;
	}
	if (file_get(fd, &file) < 0)
		return -1;
	while (done < size) {
		n_result r = store_io(file.handle, N_STORE_WRITE, (uint64_t)offset + done,
			(uint64_t)((const uint8_t *)data + done), size - done, 0, NULL);
		if (r < 0)
			return git_nocturne_failed(r);
		if (!r) {
			errno = EIO;
			return -1;
		}
		done += (size_t)r;
	}
	return (ssize_t)done;
}

ssize_t p_read(git_file fd, void *buf, size_t cnt)
{
	struct open_file file;
	ssize_t got;

	if (file_get(fd, &file) < 0)
		return -1;
	if ((got = p_pread(fd, buf, cnt, (off64_t)file.position)) > 0)
		file_set_position(fd, file.handle, file.position + (uint64_t)got);
	return got;
}

static int append(n_handle handle, const void *buf, size_t cnt, uint64_t *end)
{
	n_result r = store_io(handle, N_STORE_LOCK, 0, N_STORE_WHOLE, 0, 1, NULL);
	struct git_nocturne_entry entry;
	n_result sized;
	size_t done = 0;

	if (r < 0)
		return git_nocturne_failed(r);
	if ((sized = query_handle_entry(handle, &entry)) >= 0) {
		while (done < cnt) {
			r = store_io(handle, N_STORE_WRITE, entry.size + done,
				(uint64_t)((const uint8_t *)buf + done), cnt - done, 0, NULL);
			if (r <= 0)
				break;
			done += (size_t)r;
		}
	}
	store_io(handle, N_STORE_UNLOCK, 0, N_STORE_WHOLE, 0, 0, NULL);
	if (sized < 0)
		return git_nocturne_failed(sized);
	if (done < cnt)
		return git_nocturne_failed(r < 0 ? r : -N_ERR_IO);
	*end = entry.size + done;
	return 0;
}

int p_write(git_file fd, const void *buf, size_t cnt)
{
	struct open_file file;
	uint64_t end;

	if (file_get(fd, &file) < 0)
		return -1;
	if ((file.flags & O_ACCMODE) == O_RDONLY) {
		errno = EBADF;
		return -1;
	}
	if (file.flags & O_APPEND) {
		if (append(file.handle, buf, cnt, &end) < 0)
			return -1;
	} else {
		if (p_pwrite(fd, buf, cnt, (off64_t)file.position) < 0)
			return -1;
		end = file.position + cnt;
	}
	file_set_position(fd, file.handle, end);
	return 0;
}

off64_t p_lseek(git_file fd, off64_t offset, int whence)
{
	struct open_file file;
	int64_t base;

	if (file_get(fd, &file) < 0)
		return -1;
	switch (whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = (int64_t)file.position;
		break;
	case SEEK_END: {
		struct git_nocturne_entry entry;
		n_result r = query_handle_entry(file.handle, &entry);
		if (r < 0)
			return git_nocturne_failed(r);
		base = (int64_t)entry.size;
		break;
	}
	default:
		errno = EINVAL;
		return -1;
	}
	if ((offset < 0 && base < -offset) || (offset > 0 && base > INT64_MAX - offset)) {
		errno = EINVAL;
		return -1;
	}
	file_set_position(fd, file.handle, (uint64_t)(base + offset));
	return base + offset;
}

int p_fstat(git_file fd, struct stat *buf)
{
	struct open_file file;
	struct git_nocturne_entry entry;
	n_result r;

	if (file_get(fd, &file) < 0)
		return -1;
	if ((r = query_handle_entry(file.handle, &entry)) < 0)
		return git_nocturne_failed(r);
	entry_stat(&entry, buf);
	return 0;
}

int p_stat(const char *path, struct stat *buf)
{
	char full[GIT_PATH_MAX];
	struct git_nocturne_entry entry;

	if (complete(path, full) < 0 || git_nocturne_entry_info(full, &entry) < 0)
		return -1;
	entry_stat(&entry, buf);
	return 0;
}

int p_lstat(const char *path, struct stat *buf)
{
	return p_stat(path, buf);
}

int p_ftruncate(git_file fd, off64_t size)
{
	struct open_file file;
	n_result r;

	if (size < 0) {
		errno = EINVAL;
		return -1;
	}
	if (file_get(fd, &file) < 0)
		return -1;
	r = store_io(file.handle, N_STORE_SET_SIZE, (uint64_t)size, 0, 0, 0, NULL);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_fsync(git_file fd)
{
	struct open_file file;
	n_result r;

	p_fsync__cnt++;
	if (file_get(fd, &file) < 0)
		return -1;
	r = store_io(file.handle, N_STORE_COMMIT, 0, 0, 0, 0, NULL);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_getcwd(char *buffer_out, size_t size)
{
	mtx_lock(&cwd_lock);
	ensure_cwd_locked();
	size_t len = strlen(cwd_path);
	if (len >= size) {
		mtx_unlock(&cwd_lock);
		errno = ERANGE;
		return -1;
	}
	memcpy(buffer_out, cwd_path, len + 1);
	mtx_unlock(&cwd_lock);
	git_fs_path_mkposix(buffer_out);
	return 0;
}

int p_chdir(const char *path)
{
	char full[GIT_PATH_MAX];
	struct git_nocturne_entry entry;

	if (complete(path, full) < 0 || git_nocturne_entry_info(full, &entry) < 0)
		return -1;
	if (!entry.is_dir) {
		errno = ENOTDIR;
		return -1;
	}
	mtx_lock(&cwd_lock);
	cwd_initialized = true;
	memcpy(cwd_path, full, strlen(full) + 1);
	mtx_unlock(&cwd_lock);
	return 0;
}

int p_rename(const char *from, const char *to)
{
	char full_from[GIT_PATH_MAX], full_to[GIT_PATH_MAX];
	n_handle from_parent = 0, to_parent = 0;
	const char *from_leaf = NULL, *to_leaf = NULL;
	size_t from_len = 0, to_len = 0;
	n_result r;

	if (complete(from, full_from) < 0 || complete(to, full_to) < 0)
		return -1;
	r = open_parent(full_from, strlen(full_from), N_STORE_ACCESS_WRITE, &from_parent, &from_leaf, &from_len);
	if (r < 0)
		return git_nocturne_failed(r);
	r = open_parent(full_to, strlen(full_to), N_STORE_ACCESS_WRITE, &to_parent, &to_leaf, &to_len);
	if (r < 0) {
		n_handle_close(from_parent);
		return git_nocturne_failed(r);
	}
	struct n_store_move arg = {
		.name = make_text(from_leaf, from_len),
		.to = to_parent,
		.to_name = make_text(to_leaf, to_len),
	};
	r = n_handle_call(from_parent, N_STORE_REPLACE, &arg, sizeof(arg));
	n_handle_close(to_parent);
	n_handle_close(from_parent);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

static int entry_remove_checked(const char *path, bool want_dir, int wrong_err)
{
	char full[GIT_PATH_MAX];
	struct git_nocturne_entry entry;
	n_handle parent = 0;
	const char *leaf = NULL;
	size_t leaf_len = 0;
	n_result r;

	if (complete(path, full) < 0 || git_nocturne_entry_info(full, &entry) < 0)
		return -1;
	if (entry.is_dir != want_dir) {
		errno = wrong_err;
		return -1;
	}
	r = open_parent(full, strlen(full), N_STORE_ACCESS_WRITE, &parent, &leaf, &leaf_len);
	if (r < 0)
		return git_nocturne_failed(r);
	struct n_store_name arg = { .name = make_text(leaf, leaf_len) };
	r = n_handle_call(parent, N_STORE_REMOVE, &arg, sizeof(arg));
	n_handle_close(parent);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_unlink(const char *path)
{
	return entry_remove_checked(path, false, EISDIR);
}

int p_rmdir(const char *path)
{
	return entry_remove_checked(path, true, ENOTDIR);
}

int p_mkdir(const char *path, mode_t mode)
{
	n_handle h = 0;
	n_result r;

	GIT_UNUSED(mode);
	r = git_nocturne_open_path(path, N_STORE_ACCESS_READ,
		N_STORE_OPEN_CREATE | N_STORE_OPEN_NEW, GIT_NOCTURNE_NODE_GENERAL, &h);
	if (r < 0)
		return git_nocturne_failed(r);
	n_handle_close(h);
	return 0;
}

int p_chmod(const char *path, mode_t mode)
{
	struct stat st;
	GIT_UNUSED(mode);
	return p_stat(path, &st);
}

int p_access(const char *path, mode_t mode)
{
	struct stat st;
	GIT_UNUSED(mode);
	return p_stat(path, &st);
}

char *p_realpath(const char *path, char *resolved)
{
	char full[GIT_PATH_MAX];
	struct stat st;
	size_t length;

	if (complete(path, full) < 0 || p_stat(full, &st) < 0)
		return NULL;
	length = strlen(full);
	if (!resolved && !(resolved = git__malloc(length + 1)))
		return NULL;
	memcpy(resolved, full, length + 1);
	git_fs_path_mkposix(resolved);
	return resolved;
}

int p_readlink(const char *path, char *buf, size_t bufsiz)
{
	GIT_UNUSED(path);
	GIT_UNUSED(buf);
	GIT_UNUSED(bufsiz);
	errno = EINVAL;
	return -1;
}

int p_symlink(const char *target, const char *path)
{
	GIT_UNUSED(target);
	GIT_UNUSED(path);
	errno = ENOSYS;
	return -1;
}

int p_link(const char *target, const char *path)
{
	GIT_UNUSED(target);
	GIT_UNUSED(path);
	errno = ENOSYS;
	return -1;
}

static int modified_ns(const struct p_timeval times[2], int64_t *wall)
{
	if (!times) {
		*wall = (int64_t)n_clock_wall();
		return 0;
	}
	if (times[1].tv_sec < 0 || times[1].tv_usec < 0 || times[1].tv_usec >= 1000000 ||
	    times[1].tv_sec > (INT64_MAX - 999999999) / 1000000000) {
		errno = EINVAL;
		return -1;
	}
	*wall = (int64_t)times[1].tv_sec * 1000000000 + (int64_t)times[1].tv_usec * 1000;
	return 0;
}

int p_utimes(const char *path, const struct p_timeval times[2])
{
	int64_t wall;
	n_handle h = 0;
	n_result r;

	if (modified_ns(times, &wall) < 0)
		return -1;
	r = git_nocturne_open_path(path, N_STORE_ACCESS_WRITE, 0, NULL, &h);
	if (r < 0)
		return git_nocturne_failed(r);
	r = n_handle_call(h, N_STORE_SET_MODIFIED, &wall, sizeof(wall));
	n_handle_close(h);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_futimes(git_file fd, const struct p_timeval times[2])
{
	struct open_file file;
	int64_t wall;
	n_result r;

	if (modified_ns(times, &wall) < 0 || file_get(fd, &file) < 0)
		return -1;
	r = n_handle_call(file.handle, N_STORE_SET_MODIFIED, &wall, sizeof(wall));
	return r < 0 ? git_nocturne_failed(r) : 0;
}

#endif
