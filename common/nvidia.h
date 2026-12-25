/* Thin run-time binding to NVML, the library shipped with every NVIDIA driver.
 * Nothing from NVIDIA is needed to build, and a missing driver is not an error.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NVIDIA_H
#define NVIDIA_H

#include <glib.h>

G_BEGIN_DECLS

#define NV_MAX_GPUS 16

/* Every reading is optional: older, MIG or vGPU cards do not report all of them. */
typedef struct
{
  gint    load;                 /* percent, -1 = not reported */
  gint    temp;                 /* °C, -1 = not reported */
  guint64 mem_used, mem_total;  /* bytes, total 0 = not reported */
} NvStatus;

typedef struct
{
  gint    load;                 /* percent of the busiest GPU, -1 = not reported */
  guint64 mem;                  /* bytes, summed over all GPUs */
} NvProcess;

gboolean     nv_open        (void);     /* cheap when already open */
void         nv_close       (void);
guint        nv_count       (void);
const gchar *nv_name        (guint gpu);
gboolean     nv_status      (guint gpu, NvStatus *out);

/* pid -> NvProcess*; free with g_hash_table_unref(). */
GHashTable  *nv_processes   (void);

G_END_DECLS

#endif
