/*
 * Copyright (C) the libgit2 contributors. All rights reserved.
 * Copyright (C) Nocturne contributors.
 *
 * This file is part of libgit2, distributed under the GNU GPL v2 with
 * a Linking Exception. For full terms see the included COPYING file.
 */

#include "git2_util.h"

#ifdef GIT_NOCTURNE

#include "map.h"

int git__page_size(size_t *page_size)
{
	*page_size = N_PAGE_BYTES;
	return 0;
}

int git__mmap_alignment(size_t *alignment)
{
	*alignment = N_PAGE_BYTES;
	return 0;
}

/*
 * 読むだけに開いた文書は一つの版を読み、それを n_document_map がマップする：頁は初めて触れた時に文書から来る。書くために
 * 開いた文書はまだ変わりうる（indexer は書いている pack をマップする）ので、その範囲を新しい頁へ読む。libgit2 は文書を
 * p_write と p_pwrite で書き、マップを通しては書かない。
 */
int p_mmap(git_map *out, size_t len, int prot, int flags, int fd, off64_t offset)
{
	uint64_t start, skip;
	size_t bytes, done = 0;
	int32_t handle;
	void *pages;
	n_result r;
	char why[128];

	GIT_MMAP_VALIDATE(out, len, prot, flags);
	memset(out, 0, sizeof(*out));

	if (prot & GIT_PROT_WRITE) {
		git_error_set(GIT_ERROR_OS, "文書は読むためだけにマップする");
		return -1;
	}
	if (offset < 0 || (handle = git_nocturne_handle(fd)) < 0) {
		git_error_set(GIT_ERROR_OS, "マップできない：文書かオフセットが悪い");
		return -1;
	}

	start = (uint64_t)offset & ~(uint64_t)(N_PAGE_BYTES - 1);
	skip = (uint64_t)offset - start;
	if (GIT_ADD_SIZET_OVERFLOW(&bytes, len, (size_t)skip) ||
	    GIT_ADD_SIZET_OVERFLOW(&bytes, bytes, N_PAGE_BYTES - 1))
		return -1;
	bytes &= ~(size_t)(N_PAGE_BYTES - 1);

	if (git_nocturne_reads_only(fd)) {
		n_shared shared;

		if ((r = n_document_map((n_document){handle}, start, len + (size_t)skip, &shared)) < 0)
			goto failed;
		r = n_shared_map(shared, bytes, N_MEMORY_ACCESS_READ);
		n_handle_close((n_handle){shared.handle}); /* マップが頁を持つ */
		if (r < 0)
			goto failed;
		pages = (void *)(size_t)r;
	} else {
		/* read_write の予約は全体を commit する */
		if ((r = n_memory_reserve(bytes, 0, N_MEMORY_ACCESS_READ_WRITE, 0)) < 0)
			goto failed;
		pages = (void *)(size_t)r;
		while (done < len) {
			r = n_document_read_at((n_document){handle}, (uint64_t)offset + done,
				(uint8_t *)pages + skip + done, len - done);
			if (r <= 0)
				break;
			done += (size_t)r;
		}
		if (r < 0) {
			n_memory_release((size_t)pages, bytes);
			goto failed;
		}
		n_memory_protect((size_t)pages, bytes, N_MEMORY_ACCESS_READ);
	}

	out->base = pages;
	out->bytes = bytes;
	out->data = (char *)pages + skip;
	out->len = len;
	return 0;

failed:
	git_error_set(GIT_ERROR_OS, "マップできない：%s", git_nocturne_result_text(r, why, sizeof(why)));
	return -1;
}

int p_munmap(git_map *map)
{
	GIT_ASSERT_ARG(map);
	if (map->base)
		n_memory_release((size_t)map->base, map->bytes);
	memset(map, 0, sizeof(*map));
	return 0;
}

#endif
