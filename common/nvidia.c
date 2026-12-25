/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "nvidia.h"

#include <dlfcn.h>
#include <string.h>

/* The few NVML declarations we use. The ABI is stable across driver branches. */
typedef void *NvDevice;
typedef struct { guint gpu, memory; } NvUtil;
typedef struct { unsigned long long total, free, used; } NvMemory;
typedef struct { guint pid; unsigned long long time; guint sm, mem, enc, dec; } NvSample;
typedef struct { guint pid; unsigned long long mem; } NvProcV1;
typedef struct { guint pid; unsigned long long mem; guint gi, ci; } NvProcV2;

enum { NV_SUCCESS = 0, NV_ERR_UNINITIALIZED = 1, NV_ERR_GPU_LOST = 15, NV_ERR_DRIVER = 9,
       NV_ERR_RESET_REQUIRED = 16 };

#define MAX_PROCS   1024
#define SAMPLE_USEC (2 * G_USEC_PER_SEC)

static struct
{
  void    *lib;
  gboolean ready;
  guint    count;
  NvDevice dev[NV_MAX_GPUS];
  gchar    name[NV_MAX_GPUS][96];

  int (*init) (void);
  int (*shutdown) (void);
  int (*get_count) (guint *);
  int (*by_index) (guint, NvDevice *);
  int (*get_name) (NvDevice, char *, guint);
  int (*util) (NvDevice, NvUtil *);
  int (*memory) (NvDevice, NvMemory *);
  int (*temp) (NvDevice, int, guint *);
  int (*samples) (NvDevice, NvSample *, guint *, unsigned long long);
  int (*procs[2]) (NvDevice, guint *, void *);    /* graphics, compute */
  gboolean procs_v1[2];
} nv;

static void *
sym (const char *name)
{
  return dlsym (nv.lib, name);
}

/* Drivers before 510 lack _v3, before 460 also _v2; the oldest one has a shorter struct. */
static void
load_procs (int i, const char *base)
{
  const char *suffix[] = { "_v3", "_v2", "" };

  for (int s = 0; s < 3; s++)
    {
      gchar *name = g_strconcat (base, suffix[s], NULL);
      *(void **) &nv.procs[i] = sym (name);
      g_free (name);
      nv.procs_v1[i] = s == 2;
      if (nv.procs[i])
        return;
    }
}

void
nv_close (void)
{
  if (nv.ready)
    nv.shutdown ();
  if (nv.lib)
    dlclose (nv.lib);
  memset (&nv, 0, sizeof nv);
}

gboolean
nv_open (void)
{
  guint total = 0;

  if (nv.ready)
    return TRUE;

  nv.lib = dlopen ("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
  if (!nv.lib)
    return FALSE;

  *(void **) &nv.init = sym ("nvmlInit_v2");
  *(void **) &nv.shutdown = sym ("nvmlShutdown");
  *(void **) &nv.get_count = sym ("nvmlDeviceGetCount_v2");
  *(void **) &nv.by_index = sym ("nvmlDeviceGetHandleByIndex_v2");
  *(void **) &nv.get_name = sym ("nvmlDeviceGetName");
  *(void **) &nv.util = sym ("nvmlDeviceGetUtilizationRates");
  *(void **) &nv.memory = sym ("nvmlDeviceGetMemoryInfo");
  *(void **) &nv.temp = sym ("nvmlDeviceGetTemperature");
  *(void **) &nv.samples = sym ("nvmlDeviceGetProcessUtilization");
  load_procs (0, "nvmlDeviceGetGraphicsRunningProcesses");
  load_procs (1, "nvmlDeviceGetComputeRunningProcesses");

  if (nv.init && nv.shutdown && nv.get_count && nv.by_index && nv.init () == NV_SUCCESS)
    {
      nv.ready = TRUE;
      if (nv.get_count (&total) == NV_SUCCESS)
        for (guint i = 0; i < total && nv.count < NV_MAX_GPUS; i++)
          {
            NvDevice d;
            if (nv.by_index (i, &d) != NV_SUCCESS)
              continue;         /* no permission, or fallen off the bus */
            nv.dev[nv.count] = d;
            if (!nv.get_name || nv.get_name (d, nv.name[nv.count], sizeof nv.name[0]) != NV_SUCCESS)
              g_strlcpy (nv.name[nv.count], "NVIDIA GPU", sizeof nv.name[0]);
            nv.count++;
          }
      if (nv.count > 0)
        return TRUE;
    }
  nv_close ();
  return FALSE;
}

guint
nv_count (void)
{
  return nv.count;
}

const gchar *
nv_name (guint gpu)
{
  return gpu < nv.count ? nv.name[gpu] : "NVIDIA GPU";
}

static gboolean
is_fatal (int ret)
{
  return ret == NV_ERR_UNINITIALIZED || ret == NV_ERR_DRIVER || ret == NV_ERR_GPU_LOST
         || ret == NV_ERR_RESET_REQUIRED;
}

gboolean
nv_status (guint gpu, NvStatus *out)
{
  NvUtil   u;
  NvMemory m;
  guint    t;
  int      ru = -1, rm = -1;

  out->load = out->temp = -1;
  out->mem_used = out->mem_total = 0;
  if (gpu >= nv.count)
    return FALSE;

  if (nv.util && (ru = nv.util (nv.dev[gpu], &u)) == NV_SUCCESS)
    out->load = MIN (u.gpu, 100);
  if (nv.memory && (rm = nv.memory (nv.dev[gpu], &m)) == NV_SUCCESS)
    {
      out->mem_used = m.used;
      out->mem_total = m.total;
    }
  if (nv.temp && nv.temp (nv.dev[gpu], 0, &t) == NV_SUCCESS)
    out->temp = t;

  /* The driver went away (update, reset, unplugged eGPU): let the caller reopen it. */
  if (is_fatal (ru) || is_fatal (rm))
    {
      nv_close ();
      return FALSE;
    }
  return TRUE;
}

static NvProcess *
process (GHashTable *table, guint pid)
{
  NvProcess *p = g_hash_table_lookup (table, GUINT_TO_POINTER (pid));

  if (!p)
    {
      p = g_new0 (NvProcess, 1);
      p->load = -1;
      g_hash_table_insert (table, GUINT_TO_POINTER (pid), p);
    }
  return p;
}

static void
add_memory (GHashTable *table, guint gpu)
{
  union { NvProcV1 v1[MAX_PROCS]; NvProcV2 v2[MAX_PROCS]; } *buf = g_malloc (sizeof *buf);
  GHashTable    *seen = g_hash_table_new_full (NULL, NULL, NULL, g_free);
  GHashTableIter it;
  gpointer       key, value;

  /* A process using both graphics and compute is in both lists with the same number. */
  for (int k = 0; k < 2; k++)
    {
      guint n = MAX_PROCS;
      if (!nv.procs[k] || nv.procs[k] (nv.dev[gpu], &n, buf) != NV_SUCCESS)
        continue;
      for (guint i = 0; i < n && i < MAX_PROCS; i++)
        {
          guint    pid = nv.procs_v1[k] ? buf->v1[i].pid : buf->v2[i].pid;
          guint64  mem = nv.procs_v1[k] ? buf->v1[i].mem : buf->v2[i].mem;
          guint64 *old = g_hash_table_lookup (seen, GUINT_TO_POINTER (pid));

          if (mem == G_MAXUINT64)       /* "not available" */
            mem = 0;
          if (!old)
            {
              old = g_new0 (guint64, 1);
              g_hash_table_insert (seen, GUINT_TO_POINTER (pid), old);
            }
          *old = MAX (*old, mem);
        }
    }

  g_hash_table_iter_init (&it, seen);
  while (g_hash_table_iter_next (&it, &key, &value))
    process (table, GPOINTER_TO_UINT (key))->mem += *(guint64 *) value;
  g_hash_table_unref (seen);
  g_free (buf);
}

static void
add_load (GHashTable *table, guint gpu)
{
  NvSample   *s;
  guint       n = MAX_PROCS;
  GHashTable *latest;
  int         ret;

  if (!nv.samples)
    return;

  s = g_new0 (NvSample, MAX_PROCS);
  latest = g_hash_table_new (NULL, NULL);
  ret = nv.samples (nv.dev[gpu], s, &n, g_get_real_time () - SAMPLE_USEC);
  if (ret == NV_SUCCESS)
    {
      for (guint i = 0; i < n && i < MAX_PROCS; i++)
        {
          NvSample *old = g_hash_table_lookup (latest, GUINT_TO_POINTER (s[i].pid));
          if (s[i].pid && s[i].sm <= 100 && (!old || s[i].time > old->time))
            g_hash_table_insert (latest, GUINT_TO_POINTER (s[i].pid), &s[i]);
        }

      GHashTableIter it;
      gpointer       key, value;
      g_hash_table_iter_init (&it, latest);
      while (g_hash_table_iter_next (&it, &key, &value))
        {
          NvProcess *p = process (table, GPOINTER_TO_UINT (key));
          p->load = MAX (p->load, (gint) ((NvSample *) value)->sm);
        }
    }
  g_hash_table_unref (latest);
  g_free (s);
}

GHashTable *
nv_processes (void)
{
  GHashTable *table = g_hash_table_new_full (NULL, NULL, NULL, g_free);

  for (guint i = 0; i < nv.count; i++)
    {
      add_memory (table, i);
      add_load (table, i);
    }
  return table;
}
