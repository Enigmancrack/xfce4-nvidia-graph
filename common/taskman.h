/* Pop-up task manager opened by clicking a graph.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TASKMAN_H
#define TASKMAN_H

#include <gtk/gtk.h>
#include <libxfce4panel/libxfce4panel.h>

G_BEGIN_DECLS

typedef struct TaskMan TaskMan;

typedef enum { TASKMAN_BY_CPU, TASKMAN_BY_GPU } TaskManSort;

/* attach: the widget the window opens next to. With TASKMAN_BY_CPU the driver is only
 * opened while the window is visible; with TASKMAN_BY_GPU the caller keeps it open. */
TaskMan *taskman_new     (XfcePanelPlugin *plugin, GtkWidget *attach, TaskManSort sort);
void     taskman_free    (TaskMan *tm);
void     taskman_toggle  (TaskMan *tm, guint32 event_time);
gboolean taskman_is_open (TaskMan *tm);
void     taskman_set_gpu (TaskMan *tm, guint gpu);

gint     sys_cpu_temperature (void);    /* °C, -1 when there is no known sensor */
gboolean sys_memory          (gdouble *used, gdouble *total);   /* bytes */

G_END_DECLS

#endif
