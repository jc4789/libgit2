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
 * 開いた文書。git_file はこの表の項：文書のハンドル（契約のハンドルの番号）、p_open が開いた形、p_read と p_write と
 * p_lseek が動かす位置。空いた項は位置を通して列になる。読む側は錠の中で項をコピーするので、呼び出しの途中で表が大きく
 * なってよい。
 */
struct open_file {
	int32_t handle; /* -1 は空き */
	int flags;      /* p_open の O_* */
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

const char *git_nocturne_result_text(n_result result, char *buf, size_t size)
{
	n_result length = n_result_text(result, buf, size - 1);

	buf[length < 0 ? 0 : (size_t)length < size - 1 ? (size_t)length : size - 1] = '\0';
	return buf;
}

/* flags で開いた handle の項：その番号か、-1（その時ハンドルは閉じる）。 */
static git_file file_add(int32_t handle, int flags)
{
	size_t at;

	mtx_lock(&files_lock);
	if (files_free == SIZE_MAX) {
		size_t capacity = files_capacity ? files_capacity * 2 : 64, i;
		struct open_file *grown;

		if (capacity > INT_MAX ||
		    !(grown = git__reallocarray(files, capacity, sizeof(*grown)))) {
			mtx_unlock(&files_lock);
			n_handle_close((n_handle){handle});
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

/* fd の項のコピー：0 か、errno EBADF の -1。 */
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

static void file_set_position(git_file fd, int32_t handle, uint64_t position)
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

int32_t git_nocturne_handle(git_file fd)
{
	struct open_file file;

	return file_get(fd, &file) < 0 ? -1 : file.handle;
}

/* path を完全にし（Nocturne の呼び出しは完全なパスを取る）、"." と ".." を解いて NUL で終える：0 か -1。 */
static int complete(const char *path, char out[GIT_PATH_MAX])
{
	n_result r = n_path_complete(path, strlen(path), out, GIT_PATH_MAX - 1);

	if (r < 0)
		return git_nocturne_failed(r);
	if (r > GIT_PATH_MAX - 1) {
		errno = ENAMETOOLONG;
		return -1;
	}
	out[r] = '\0';
	return 0;
}

int git_nocturne_entry_info(const char *full, struct n_entry *entry)
{
	n_result r;

	memset(entry, 0, sizeof(*entry));
	entry->bytes = sizeof(*entry);
	r = n_entry_info(full, strlen(full), entry);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

n_result git_nocturne_folder_list(const char *full, struct n_entry **entries)
{
	size_t length = strlen(full);
	n_result count = n_folder_list(full, length, NULL, 0, sizeof(struct n_entry), 0);

	/* 数を聞いてから読む。その間に項が増えれば読み直す */
	*entries = NULL;
	while (count >= 0) {
		size_t capacity = (size_t)count + 1, i;
		struct n_entry *list = git__calloc(capacity, sizeof(*list));
		n_result total;

		if (!list)
			return -N_ERR_NO_MEMORY;
		for (i = 0; i < capacity; i++)
			list[i].bytes = sizeof(list[i]);
		total = n_folder_list(full, length, list, capacity, sizeof(*list), 0);
		if (total >= 0 && (size_t)total <= capacity) {
			*entries = list;
			return total;
		}
		git__free(list);
		count = total;
	}
	return count;
}

static void entry_stat(const struct n_entry *entry, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_dev = 1;
	st->st_ino = entry->id;
	st->st_mode = entry->kind == N_KIND_FOLDER ? (S_IFDIR | 0755) : (S_IFREG | 0644);
	st->st_nlink = 1;
	st->st_uid = entry->owner;
	st->st_size = (int64_t)entry->size;
	st->st_mtim.tv_sec = entry->modified;
	st->st_mtim.tv_nsec = entry->modified_ns;
	st->st_atim = st->st_mtim;
	st->st_ctim = st->st_mtim;
}

static n_result open_document(const char *path, int flags, n_document *document)
{
	size_t length = strlen(path);
	n_result r;

	if ((flags & O_CREAT) && (flags & O_EXCL))
		return n_document_open(path, length, N_DOCUMENT_ACCESS_CREATE, document);
	if ((flags & O_ACCMODE) == O_RDONLY)
		return n_document_open(path, length, N_DOCUMENT_ACCESS_READ, document);

	r = n_document_open(path, length, N_DOCUMENT_ACCESS_EDIT, document);
	if (r == -N_ERR_NOT_FOUND && (flags & O_CREAT)) {
		r = n_document_open(path, length, N_DOCUMENT_ACCESS_CREATE, document);
		if (r == -N_ERR_EXISTS) /* その間にほかが作った */
			r = n_document_open(path, length, N_DOCUMENT_ACCESS_EDIT, document);
	}
	if (r >= 0 && (flags & O_TRUNC)) {
		r = n_document_set_size(*document, 0);
		if (r < 0)
			n_handle_close((n_handle){document->handle});
	}
	return r;
}

int p_open(const char *path, int flags, ...)
{
	char full[GIT_PATH_MAX];
	n_document document;
	n_result r;

	if (complete(path, full) < 0)
		return -1;
	if ((r = open_document(full, flags, &document)) < 0)
		return git_nocturne_failed(r);
	return file_add(document.handle, flags);
}

int p_creat(const char *path, mode_t mode)
{
	return p_open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int p_close(git_file fd)
{
	int32_t handle;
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

	r = n_handle_close((n_handle){handle});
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
		n_result r = n_document_read_at((n_document){file.handle}, (uint64_t)offset + done,
			(uint8_t *)data + done, size - done);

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
		n_result r = n_document_write_at((n_document){file.handle}, (uint64_t)offset + done,
			(const uint8_t *)data + done, size - done);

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

/* 文書の終わりに書く：文書の全体の錠が、足すほかの者を同じ終わりに書かせない。 */
static int append(int32_t handle, const void *buf, size_t cnt, uint64_t *end)
{
	n_document document = {handle};
	n_result r = n_document_claim(document, 0, N_DOCUMENT_WHOLE, N_DOCUMENT_CLAIM_KIND_EXCLUSIVE, 1), sized;
	uint64_t size = 0;
	size_t done = 0;

	if (r < 0)
		return git_nocturne_failed(r);
	if ((sized = n_document_size(document, &size)) >= 0) {
		while (done < cnt) {
			r = n_document_write_at(document, size + done, (const uint8_t *)buf + done, cnt - done);
			if (r <= 0)
				break;
			done += (size_t)r;
		}
	}
	n_document_release(document, 0, N_DOCUMENT_WHOLE);
	if (sized < 0)
		return git_nocturne_failed(sized);
	if (done < cnt)
		return git_nocturne_failed(r < 0 ? r : -N_ERR_IO);
	*end = size + done;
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
		uint64_t size = 0;
		n_result r = n_document_size((n_document){file.handle}, &size);

		if (r < 0)
			return git_nocturne_failed(r);
		base = (int64_t)size;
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
	struct n_entry entry = {.bytes = sizeof(entry)};
	n_result r;

	if (file_get(fd, &file) < 0)
		return -1;
	if ((r = n_document_info((n_document){file.handle}, &entry)) < 0)
		return git_nocturne_failed(r);
	entry_stat(&entry, buf);
	return 0;
}

int p_stat(const char *path, struct stat *buf)
{
	char full[GIT_PATH_MAX];
	struct n_entry entry;

	if (complete(path, full) < 0 || git_nocturne_entry_info(full, &entry) < 0)
		return -1;
	entry_stat(&entry, buf);
	return 0;
}

/* Nocturne にリンクは無い：項は名指すものそのもの。 */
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
	r = n_document_set_size((n_document){file.handle}, (uint64_t)size);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_fsync(git_file fd)
{
	struct open_file file;
	n_result r;

	p_fsync__cnt++;
	if (file_get(fd, &file) < 0)
		return -1;
	r = n_document_commit((n_document){file.handle}, N_DOCUMENT_COMMIT_KIND_WAIT);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_getcwd(char *buffer_out, size_t size)
{
	n_result length = size > 0 ? n_folder(buffer_out, size - 1) : -N_ERR_TOO_LARGE;

	if (length < 0 && length != -N_ERR_TOO_LARGE)
		return git_nocturne_failed(length);
	if (length < 0 || (size_t)length > size - 1) {
		errno = ERANGE;
		return -1;
	}
	buffer_out[length] = '\0';
	git_fs_path_mkposix(buffer_out);
	return 0;
}

int p_chdir(const char *path)
{
	n_result r = n_folder_set(path, strlen(path));

	return r < 0 ? git_nocturne_failed(r) : 0;
}

/* 文書の名前が、一つの commit でほかの文書の名前に替わる（n_entry_replace）。 */
int p_rename(const char *from, const char *to)
{
	char full_from[GIT_PATH_MAX], full_to[GIT_PATH_MAX];
	n_result r;

	if (complete(from, full_from) < 0 || complete(to, full_to) < 0)
		return -1;
	r = n_entry_replace(full_from, strlen(full_from), full_to, strlen(full_to));
	return r < 0 ? git_nocturne_failed(r) : 0;
}

/* 項が種類 kind（N_KIND_*）か、errno がそうでないわけを言う：0 か -1。 */
static int entry_is(const char *full, enum n_kind kind, int other)
{
	struct n_entry entry;

	if (git_nocturne_entry_info(full, &entry) < 0)
		return -1;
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

	if (complete(path, full) < 0 || entry_is(full, N_KIND_DOCUMENT, EISDIR) < 0)
		return -1;
	r = n_entry_remove(full, strlen(full));
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_rmdir(const char *path)
{
	char full[GIT_PATH_MAX];
	n_result r;

	if (complete(path, full) < 0 || entry_is(full, N_KIND_FOLDER, ENOTDIR) < 0)
		return -1;
	r = n_entry_remove(full, strlen(full));
	return r < 0 ? git_nocturne_failed(r) : 0;
}

int p_mkdir(const char *path, mode_t mode)
{
	char full[GIT_PATH_MAX];
	n_result r;

	GIT_UNUSED(mode);
	if (complete(path, full) < 0)
		return -1;
	r = n_folder_create(full, strlen(full));
	return r < 0 ? git_nocturne_failed(r) : 0;
}

/* mode は無い：何も変わらず、p_stat は同じ mode を見せる（repository.c は core.filemode を false と見る）。 */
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

/* Nocturne にリンクは無い。 */
int p_readlink(const char *path, char *buf, size_t bufsiz)
{
	GIT_UNUSED(path);
	GIT_UNUSED(buf);
	GIT_UNUSED(bufsiz);
	errno = EINVAL; /* 項はリンクでない */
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

/* C: が持つ時刻は変えた時刻の一つ：times[1]（無ければ今）を壁時計の ns で置き、times[0]（読んだ時刻）は持たない。 */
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
	char full[GIT_PATH_MAX];
	int64_t wall;
	n_result r;

	if (modified_ns(times, &wall) < 0 || complete(path, full) < 0)
		return -1;
	r = n_entry_set_modified(full, strlen(full), wall);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

/* 文書の次の保存が記録する時刻（n_document_set_modified）。読むだけに開いた文書は denied。 */
int p_futimes(git_file fd, const struct p_timeval times[2])
{
	struct open_file file;
	int64_t wall;
	n_result r;

	if (modified_ns(times, &wall) < 0 || file_get(fd, &file) < 0)
		return -1;
	r = n_document_set_modified((n_document){file.handle}, wall);
	return r < 0 ? git_nocturne_failed(r) : 0;
}

#endif
