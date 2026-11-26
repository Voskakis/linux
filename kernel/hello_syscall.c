// SPDX-License-Identifier: GPL-2.0
/*
 * hello system call implementation
 */

#include <linux/kernel.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/slab.h>

#define HELLO_MSG "Hello "

static int do_k22_hello(const char *input, size_t in_size, char *output,
			size_t out_size)
{
	pr_info("I miss Alexis Delis! But I managed to invoke a dummy syscall...\n");
	return 0;
}

SYSCALL_DEFINE4(k22_hello, const char __user *, input, size_t, in_size,
		char __user *, output, size_t, out_size)
{
	return do_k22_hello(input, in_size, output, out_size);
}