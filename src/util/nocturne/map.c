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
	*page_size = KABI_PAGE_SIZE;
	return 0;
}

int git__mmap_alignment(size_t *alignment)
{
	*alignment = KABI_PAGE_SIZE;
	return 0;
}

/*
 * A document opened only to read reads one version, which n_document_map maps:
 * a page comes from the document when it is first touched. One opened to write
 * may still change (the indexer maps the pack it is writing), so its range is
 * read into fresh pages. libgit2 writes documents with p_write and p_pwrite,
 * never through a map.
 */
int p_mmap(git_map *out, size_t len, int prot, int flags, int fd, off64_t offset)
{
	uint64_t start, skip;
	size_t bytes, done = 0;
	n_handle handle;
	void *pages;
	n_result r;

	GIT_MMAP_VALIDATE(out, len, prot, flags);
	memset(out, 0, sizeof(*out));

	if (prot & GIT_PROT_WRITE) {
		git_error_set(GIT_ERROR_OS, "documents are mapped only to read");
		return -1;
	}
	if (offset < 0 || (handle = git_nocturne_handle(fd)) < 0) {
		git_error_set(GIT_ERROR_OS, "failed to mmap: bad document or offset");
		return -1;
	}

	start = (uint64_t)offset & ~(KABI_PAGE_SIZE - 1);
	skip = (uint64_t)offset - start;
	if (GIT_ADD_SIZET_OVERFLOW(&bytes, len, (size_t)skip) ||
	    GIT_ADD_SIZET_OVERFLOW(&bytes, bytes, KABI_PAGE_SIZE - 1))
		return -1;
	bytes &= ~(size_t)(KABI_PAGE_SIZE - 1);

	if (git_nocturne_reads_only(fd)) {
		n_handle shared = n_document_map(handle, start, len + (size_t)skip);

		if (shared < 0) {
			r = shared;
			goto failed;
		}
		r = n_shared_map(shared, bytes, KABI_MEMORY_READ, &pages);
		n_handle_close(shared); /* the mapping keeps the pages */
		if (r < 0)
			goto failed;
	} else {
		if ((r = n_memory_reserve(bytes, 0, KABI_MEMORY_READ_WRITE, 0, &pages)) < 0)
			goto failed;
		while (done < len) {
			r = n_document_read_at(handle, (uint64_t)offset + done, (char *)pages + skip + done, len - done);
			if (r <= 0)
				break;
			done += (size_t)r;
		}
		if (r < 0) {
			n_memory_release(pages, bytes);
			goto failed;
		}
		n_memory_protect(pages, bytes, KABI_MEMORY_READ);
	}

	out->base = pages;
	out->bytes = bytes;
	out->data = (char *)pages + skip;
	out->len = len;
	return 0;

failed:
	git_error_set(GIT_ERROR_OS, "failed to mmap: %s", n_result_text(r));
	return -1;
}

int p_munmap(git_map *map)
{
	GIT_ASSERT_ARG(map);
	if (map->base)
		n_memory_release(map->base, map->bytes);
	memset(map, 0, sizeof(*map));
	return 0;
}

#endif
