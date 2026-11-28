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

/*
 * The open documents. A git_file is a slot of this table: the document's
 * handle, how p_open opened it and the position p_read, p_write and p_lseek
 * move. Free slots make a list through their position. Readers copy a slot
 * under the lock, so the table may grow while a call is in flight.
 */
struct open_file {
	n_handle handle; /* -1: free */
	int flags;       /* p_open's O_* */
	uint64_t position;
};

static struct open_file *files;
static size_t files_capacity;
static size_t files_free = SIZE_MAX; /* the first free slot */
static mtx_t files_lock; /* zeroed: an unlocked plain mutex */

int git_nocturne_failed(n_result result)
{
	errno = (int)(result < 0 ? -result : result);
	return -1;
}

/* A slot for handle, opened with flags: its number, or -1 (the handle is closed then). */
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
			grown[i].handle = -1;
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

/* fd's slot, copied: 0, or -1 with errno EBADF. */
static int file_get(git_file fd, struct open_file *out)
{
	int result = 0;

	mtx_lock(&files_lock);
	if (fd < 0 || (size_t)fd >= files_capacity || files[fd].handle < 0) {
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

	return file_get(fd, &file) < 0 ? -1 : file.handle;
}

/* path made complete (Nocturne's calls take complete paths), with "." and ".." resolved: 0, or -1. */
static int complete(const char *path, char out[GIT_PATH_MAX])
{
	n_result r = n_path_complete(path, out, GIT_PATH_MAX);

	return r < 0 ? git_nocturne_failed(r) : 0;
}

static void entry_stat(const struct kabi_entry *entry, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_dev = 1;
	st->st_ino = entry->id;
	st->st_mode = entry->kind == KABI_KIND_FOLDER ? (S_IFDIR | 0755) : (S_IFREG | 0644);
	st->st_nlink = 1;
	st->st_uid = entry->owner;
	st->st_size = (int64_t)entry->size;
	st->st_mtim.tv_sec = entry->modified;
	st->st_mtim.tv_nsec = entry->modified_ns;
	st->st_atim = st->st_mtim;
	st->st_ctim = st->st_mtim;
}

static n_handle open_document(const char *path, int flags)
{
	n_handle handle;

	if ((flags & O_CREAT) && (flags & O_EXCL))
		return n_document_open(path, KABI_DOCUMENT_CREATE);
	if ((flags & O_ACCMODE) == O_RDONLY)
		return n_document_open(path, KABI_DOCUMENT_READ);

	handle = n_document_open(path, KABI_DOCUMENT_EDIT);
	if (handle == -KABI_ERR_NOT_FOUND && (flags & O_CREAT)) {
		handle = n_document_open(path, KABI_DOCUMENT_CREATE);
		if (handle == -KABI_ERR_EXISTS) /* another made it meanwhile */
			handle = n_document_open(path, KABI_DOCUMENT_EDIT);
	}
	if (handle >= 0 && (flags & O_TRUNC)) {
		n_result r = n_document_set_size(handle, 0);

		if (r < 0) {
			n_handle_close(handle);
			return (n_handle)r;
		}
	}
	return handle;
}

int p_open(const char *path, int flags, ...)
{
	char full[GIT_PATH_MAX];
	n_handle handle;

	if (complete(path, full) < 0)
		return -1;
	if ((handle = open_document(full, flags)) < 0)
		return git_nocturne_failed(handle);
	return file_add(handle, flags);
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
	if (fd < 0 || (size_t)fd >= files_capacity || files[fd].handle < 0) {
		mtx_unlock(&files_lock);
		errno = EBADF;
		return -1;
	}
	handle = files[fd].handle;
	files[fd].handle = -1;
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
		n_result r = n_document_read_at(file.handle, (uint64_t)offset + done,
			(char *)data + done, size - done);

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
		n_result r = n_document_write_at(file.handle, (uint64_t)offset + done,
			(const char *)data + done, size - done);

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

/* At the end of the document: the claim keeps another appender off the same end. */
static int append(n_handle handle, const void *buf, size_t cnt, uint64_t *end)
{
	n_result r = n_document_claim(handle, KABI_CLAIM_EXCLUSIVE, true), size = 0;
	size_t done = 0;

	if (r < 0)
		return git_nocturne_failed(r);
	if ((size = n_document_size(handle)) >= 0) {
		while (done < cnt) {
			r = n_document_write_at(handle, (uint64_t)size + done, (const char *)buf + done, cnt - done);
			if (r <= 0)
				break;
			done += (size_t)r;
		}
	}
	n_document_release(handle);
	if (size < 0)
		return git_nocturne_failed(size);
	if (done < cnt)
		return git_nocturne_failed(r < 0 ? r : -KABI_ERR_IO);
	*end = (uint64_t)size + done;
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
	case SEEK_END:
		if ((base = n_document_size(file.handle)) < 0)
			return git_nocturne_failed(base);
		break;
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
	struct kabi_entry entry;
	n_result r;

	if (file_get(fd, &file) < 0)
		return -1;
	if ((r = n_document_info(file.handle, &entry)) < 0)
		return git_nocturne_failed(r);
	entry_stat(&entry, buf);
	return 0;
}

int p_stat(const char *path, struct stat *buf)
{
	char full[GIT_PATH_MAX];
	struct kabi_entry entry;
	n_result r;

	if (complete(path, full) < 0)
		return -1;
	if ((r = n_entry_info(full, &entry)) < 0)
		return git_nocturne_failed(r);
	entry_stat(&entry, buf);
	return 0;
}

/* Nocturne has no links: an entry is what it names. */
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
	r = n_document_set_size(file.handle, (uint64_t)size);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_fsync(git_file fd)
{
	struct open_file file;
	n_result r;

	p_fsync__cnt++;
	if (file_get(fd, &file) < 0)
		return -1;
	r = n_document_commit(file.handle, KABI_COMMIT_WAIT);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_getcwd(char *buffer_out, size_t size)
{
	const char *folder = n_folder();
	size_t length = strlen(folder);

	if (length + 1 > size) {
		errno = ERANGE;
		return -1;
	}
	memcpy(buffer_out, folder, length + 1);
	git_fs_path_mkposix(buffer_out);
	return 0;
}

int p_chdir(const char *path)
{
	n_result r = n_folder_set(path);

	return r < 0 ? git_nocturne_failed(r) : 0;
}

/* A document's name takes another's in one commit (n_entry_replace). */
int p_rename(const char *from, const char *to)
{
	char full_from[GIT_PATH_MAX], full_to[GIT_PATH_MAX];
	n_result r;

	if (complete(from, full_from) < 0 || complete(to, full_to) < 0)
		return -1;
	r = n_entry_replace(full_from, full_to);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

/* entry is kind (KABI_KIND_*), or errno says why not: 0 or -1. */
static int entry_is(const char *full, uint32_t kind, int other)
{
	struct kabi_entry entry;
	n_result r = n_entry_info(full, &entry);

	if (r < 0)
		return git_nocturne_failed(r);
	if (entry.kind != kind) {
		errno = other;
		return -1;
	}
	return 0;
}

int p_unlink(const char *path)
{
	char full[GIT_PATH_MAX];
	n_result r;

	if (complete(path, full) < 0 || entry_is(full, KABI_KIND_DOCUMENT, EISDIR) < 0)
		return -1;
	r = n_entry_remove(full);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_rmdir(const char *path)
{
	char full[GIT_PATH_MAX];
	n_result r;

	if (complete(path, full) < 0 || entry_is(full, KABI_KIND_FOLDER, ENOTDIR) < 0)
		return -1;
	r = n_entry_remove(full);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_mkdir(const char *path, mode_t mode)
{
	char full[GIT_PATH_MAX];
	n_result r;

	GIT_UNUSED(mode);
	if (complete(path, full) < 0)
		return -1;
	r = n_folder_create(full);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

/* No modes: nothing changes, and p_stat shows the same mode (repository.c finds core.filemode false). */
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

/* Nocturne has no links and keeps an entry's time itself. */
int p_readlink(const char *path, char *buf, size_t bufsiz)
{
	GIT_UNUSED(path);
	GIT_UNUSED(buf);
	GIT_UNUSED(bufsiz);
	errno = EINVAL; /* the entry is not a link */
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

int p_utimes(const char *path, const struct p_timeval times[2])
{
	GIT_UNUSED(path);
	GIT_UNUSED(times);
	errno = ENOSYS;
	return -1;
}

int p_futimes(git_file fd, const struct p_timeval times[2])
{
	GIT_UNUSED(fd);
	GIT_UNUSED(times);
	errno = ENOSYS;
	return -1;
}

#endif
