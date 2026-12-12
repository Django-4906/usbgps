#ifndef _SHIM_CUTILS_NATIVE_HANDLE_H
#define _SHIM_CUTILS_NATIVE_HANDLE_H

#include "halcompat.h"

typedef struct native_handle {
	int version;
	int numFds;
	int numInts;
	int data[0];
} native_handle_t;

typedef const native_handle_t *buffer_handle_t;

#endif