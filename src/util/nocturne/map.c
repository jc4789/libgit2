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
	uint64_t p = n_memory_page_bytes();
	*page_size = p ? (size_t)p : 4096;
	return 0;
}

int git__mmap_alignment(size_t *alignment)
{
	return git__page_size(alignment);
}

struct section_create_frame {
	struct n_frame head;
	struct n_section_create payload;
	n_handle handle;
};

static n_result store_read_at(n_handle file, uint64_t offset, void *dst, size_t len)
{
	struct n_io_sqe sqe = {
		.op = N_STORE_READ,
		.handle = file,
		.key = 0,
		.flags = 0,
		.args = { offset, (uint64_t)dst, (uint64_t)len, 0 },
	};
	return n_io_call(&sqe, NULL);
}

int p_mmap(git_map *out, size_t len, int prot, int flags, int fd, off64_t offset)
{
	uint64_t start, skip;
	size_t page_size = 4096;
	size_t bytes, done = 0;
	n_handle handle;
	void *pages = NULL;
	n_result r = 0;
	char why[128];

	GIT_MMAP_VALIDATE(out, len, prot, flags);
	memset(out, 0, sizeof(*out));
	git__page_size(&page_size);

	if (prot & GIT_PROT_WRITE) {
		git_error_set(GIT_ERROR_OS, "ファイルは読むためだけにマップする");
		return -1;
	}
	if (offset < 0 || (handle = git_nocturne_handle(fd)) == 0) {
		git_error_set(GIT_ERROR_OS, "マップできない：ファイルかオフセットが悪い");
		return -1;
	}

	start = (uint64_t)offset & ~(uint64_t)(page_size - 1);
	skip = (uint64_t)offset - start;
	if (GIT_ADD_SIZET_OVERFLOW(&bytes, len, (size_t)skip) ||
	    GIT_ADD_SIZET_OVERFLOW(&bytes, bytes, page_size - 1))
		return -1;
	bytes &= ~(size_t)(page_size - 1);

	if (git_nocturne_reads_only(fd)) {
		const struct n_startup_frame *sf = n_process_startup();
		n_handle job = sf ? sf->job : 0;
		struct section_create_frame req = {
			.head = n_frame_head(N_SECTION_CREATE_SCHEMA, sizeof(struct n_section_create), 1),
			.payload = {
				.kind = N_SECTION_FILE,
				.bytes = (uint64_t)bytes,
				.flags = 0,
				.source = 1,
				.offset = start,
				.cache = 0,
				.numa = 0,
			},
			.handle = handle,
		};
		struct n_frames frames = {
			.params = &req.head,
			.params_bytes = sizeof(req),
		};
		n_text ty = { (const uint8_t *)N_TYPE_SECTION, sizeof(N_TYPE_SECTION) - 1 };
		n_handle section = 0;
		if (n_object_create(ty, job, &frames, &section) >= 0) {
			r = n_section_map(section, 0, 0, (uint64_t)bytes, N_MEMORY_READ, &pages);
			n_handle_close(section);
			if (r >= 0 && pages) {
				out->base = pages;
				out->bytes = bytes;
				out->data = (char *)pages + skip;
				out->len = len;
				return 0;
			}
			pages = NULL;
		}
	}

	if ((r = n_memory_reserve(0, (uint64_t)bytes, 0, 0, N_MEMORY_READ | N_MEMORY_WRITE, 0, &pages)) < 0 || !pages)
		goto failed;

	while (done < len) {
		r = store_read_at(handle, (uint64_t)offset + done, (uint8_t *)pages + skip + done, len - done);
		if (r <= 0)
			break;
		done += (size_t)r;
	}
	if (r < 0) {
		n_memory_release(0, pages, (uint64_t)bytes);
		goto failed;
	}
	n_memory_protect(0, pages, (uint64_t)bytes, N_MEMORY_READ);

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
		n_memory_release(0, map->base, (uint64_t)map->bytes);
	memset(map, 0, sizeof(*map));
	return 0;
}

#endif
