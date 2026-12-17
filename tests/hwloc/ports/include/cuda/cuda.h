/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright © 2015 Inria.  All rights reserved.
 * See COPYING in top-level directory.
 */

#ifndef HWLOC_PORT_CUDA_CUDA_H
#define HWLOC_PORT_CUDA_CUDA_H

#define CUDA_VERSION 4000

typedef int CUdevice;

typedef int CUresult;
#define CUDA_SUCCESS 0

extern CUresult cuInit(int);

extern CUresult cuDeviceGetCount(int*);

extern CUresult cuDeviceGet(CUdevice*, int);

extern CUresult cuDeviceGetAttribute(int*, int, CUdevice);
#define CU_DEVICE_ATTRIBUTE_PCI_DOMAIN_ID 1
#define CU_DEVICE_ATTRIBUTE_PCI_BUS_ID 2
#define CU_DEVICE_ATTRIBUTE_PCI_DEVICE_ID 3

#endif /* HWLOC_PORT_CUDA_CUDA_H */
