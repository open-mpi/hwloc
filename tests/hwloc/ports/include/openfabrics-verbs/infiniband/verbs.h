/*
 * SPDX-License-Identifier: BSD-3-Clause
 * Copyright © 2020-2026 Inria.  All rights reserved.
 * See COPYING in top-level directory.
 */

#ifndef HWLOC_PORT_INFINIBAND_VERBS_H
#define HWLOC_PORT_INFINIBAND_VERBS_H

struct ibv_device;

extern char *ibv_get_device_name(struct ibv_device*);
extern struct ibv_device** ibv_get_device_list(int*);
extern void ibv_free_device_list(struct ibv_device**);

#endif /* HWLOC_PORT_INFINIBAND_VERBS_H */
