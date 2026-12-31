/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include "r33_os.h"

uint64_t
r33_now_ms(void)
{
	uint64_t absolute, nanoseconds;
	clock_get_uptime(&absolute);
	absolutetime_to_nanoseconds(absolute, &nanoseconds);
	return nanoseconds / UINT64_C(1000000);
}

int
r33_file_read(const char *path, size_t maximum, uint8_t **out, size_t *length)
{
	vfs_context_t context;
	vnode_t node = NULLVP;
	struct vnode_attr attributes;
	uint8_t *memory = NULL;
	size_t size = 0;
	int error, residual = 0, close_error;
	*out = NULL;
	*length = 0;
	context = vfs_context_create(NULL);
	if (context == NULL)
		return ENOMEM;
	error = vnode_open(path, FREAD, 0, 0, &node, context);
	if (error != 0)
		goto done;
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	error = vnode_getattr(node, &attributes, context);
	if (error == 0 && (!VATTR_IS_SUPPORTED(&attributes, va_data_size) ||
	    attributes.va_data_size < 64 || attributes.va_data_size > maximum || vnode_vtype(node) != VREG))
		error = EINVAL;
	if (error == 0) {
		size = (size_t)attributes.va_data_size;
		memory = IOMalloc(size);
		if (memory == NULL)
			error = ENOMEM;
	}
	if (error == 0)
		error = vn_rdwr(UIO_READ, node, (caddr_t)memory, (int)size, 0, UIO_SYSSPACE,
		    IO_NOAUTH, vfs_context_ucred(context), &residual, vfs_context_proc(context));
	if (error == 0 && residual != 0)
		error = EIO;
	close_error = vnode_close(node, FREAD, context);
	if (error == 0)
		error = close_error;
done:
	vfs_context_rele(context);
	if (error != 0) {
		if (memory != NULL)
			IOFree(memory, size);
		return error;
	}
	*out = memory;
	*length = size;
	return 0;
}
