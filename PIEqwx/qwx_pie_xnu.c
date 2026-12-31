/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * The part of qwx_pie_os.h that needs xnu's BSD headers: firmware files,
 * read with the vnode calls.
 */
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include "qwx_pie_os.h"

void *pie80211_malloc(size_t size, int type, int flags);
void pie80211_free(void *p, int type, size_t size);

int
qwx_pie_os_readfile(const char *path, size_t size, unsigned char **bufp)
{
	struct vnode_attr va;
	vfs_context_t ctx;
	vnode_t vp = NULLVP;
	unsigned char *buf = NULL;
	int error, resid = 0;

	ctx = vfs_context_create(NULL);
	if (ctx == NULL)
		return ENOMEM;
	error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
	if (error != 0) {
		vfs_context_rele(ctx);
		return error;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	error = vnode_getattr(vp, &va, ctx);
	if (error == 0 && (!VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size != size))
		error = EFBIG;
	if (error == 0) {
		buf = pie80211_malloc(size, 1, 0);
		if (buf == NULL)
			error = ENOMEM;
	}
	if (error == 0)
		error = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)size, 0, UIO_SYSSPACE, IO_NOAUTH,
		    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	if (error == 0 && resid != 0)
		error = EIO;
	(void)vnode_close(vp, FREAD, ctx);
	vfs_context_rele(ctx);
	if (error != 0) {
		if (buf != NULL)
			pie80211_free(buf, 1, size);
		return error;
	}
	*bufp = buf;
	return 0;
}
