/* NVIDIA GPU load graph for the XFCE panel, styled after xfce4-cpugraph-plugin.
 * Left: bars with the current GPU load and used VRAM. Right: load history.
 * Clicking the graph opens the task manager.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "../common/nvidia.h"
#include "../common/taskman.h"

#include <math.h>
#include <stdlib.h>

#define HISTORY     128   /* samples, one pixel each */
#define INTERVAL_MS 250
#define BAR_W       4
#define BAR_GAP     2
#define MARGIN      8
#define BARS_W      (2 * BAR_W + 2 * BAR_GAP)
#define RETRY_TICKS 20    /* without a driver, look for it again every 5 s */

static const double COL_LOW[3]  = { 0.02, 0.50, 0.16 };
static const double COL_HIGH[3] = { 0.55, 1.00, 0.10 };
static const double COL_BARS[3] = { 0.10, 0.78, 0.20 };

typedef struct
{
  XfcePanelPlugin *plugin;
  GtkWidget *area;
  GtkWidget *tip;         /* label shown as the tooltip */
  GtkWidget *gpu_item;    /* right-click menu, only with several GPUs */
  TaskMan   *taskman;
  guint      timer;
  guint      gpu;
  int        retry;
  float      history[HISTORY];
  int        head;        /* newest sample */
  float      load, vram;
} GpuGraph;

static void
set_tip (GpuGraph *g, const NvStatus *s)
{
  GString *tip = g_string_new (NULL);

  if (!s)
    g_string_append (tip, "NVIDIA driver is not responding");
  else
    {
      if (nv_count () > 1)
        g_string_append_printf (tip, "%s\n", nv_name (g->gpu));
      if (s->load >= 0)
        g_string_append_printf (tip, "GPU usage: %d%%", s->load);
      else
        g_string_append (tip, "GPU usage: n/a");
      if (s->mem_total)
        g_string_append_printf (tip, "\nVRAM: %.1f / %.1f GiB", s->mem_used / 1073741824.0,
                                s->mem_total / 1073741824.0);
      if (s->temp >= 0)
        g_string_append_printf (tip, "\nTemperature: %d °C", s->temp);
    }
  /* Not gtk_widget_set_tooltip_text(): that restarts the tooltip delay on every call,
   * so with this refresh rate the tooltip would never appear. */
  if (g_strcmp0 (tip->str, gtk_label_get_text (GTK_LABEL (g->tip))))
    gtk_label_set_text (GTK_LABEL (g->tip), tip->str);
  g_string_free (tip, TRUE);
}

static void
gpu_toggled (GtkCheckMenuItem *item, gpointer data)
{
  GpuGraph *g = data;
  GKeyFile *rc;
  gchar    *path;

  if (!gtk_check_menu_item_get_active (item))
    return;
  g->gpu = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (item), "gpu"));
  taskman_set_gpu (g->taskman, g->gpu);

  path = xfce_panel_plugin_save_location (g->plugin, TRUE);
  if (!path)
    return;
  rc = g_key_file_new ();
  g_key_file_set_integer (rc, "gpugraph", "gpu", g->gpu);
  g_key_file_save_to_file (rc, path, NULL);
  g_key_file_unref (rc);
  g_free (path);
}

static void
load_config (GpuGraph *g)
{
  gchar    *path = xfce_panel_plugin_lookup_rc_file (g->plugin);
  GKeyFile *rc = g_key_file_new ();

  if (path && g_key_file_load_from_file (rc, path, G_KEY_FILE_NONE, NULL))
    g->gpu = MAX (g_key_file_get_integer (rc, "gpugraph", "gpu", NULL), 0);
  g_key_file_unref (rc);
  g_free (path);
}

static void
add_gpu_menu (GpuGraph *g)
{
  GtkWidget *menu, *item;
  GSList    *group = NULL;

  if (g->gpu_item || nv_count () < 2)
    return;
  g->gpu_item = gtk_menu_item_new_with_label ("Graphics card");
  menu = gtk_menu_new ();
  for (guint i = 0; i < nv_count (); i++)
    {
      gchar *label = g_strdup_printf ("%u: %s", i, nv_name (i));
      item = gtk_radio_menu_item_new_with_label (group, label);
      group = gtk_radio_menu_item_get_group (GTK_RADIO_MENU_ITEM (item));
      g_object_set_data (G_OBJECT (item), "gpu", GUINT_TO_POINTER (i));
      gtk_check_menu_item_set_active (GTK_CHECK_MENU_ITEM (item), i == g->gpu);
      g_signal_connect (item, "toggled", G_CALLBACK (gpu_toggled), g);
      gtk_menu_shell_append (GTK_MENU_SHELL (menu), item);
      g_free (label);
    }
  gtk_menu_item_set_submenu (GTK_MENU_ITEM (g->gpu_item), menu);
  gtk_widget_show_all (g->gpu_item);
  xfce_panel_plugin_menu_insert_item (g->plugin, GTK_MENU_ITEM (g->gpu_item));
}

static gboolean
tick (gpointer data)
{
  GpuGraph *g = data;
  NvStatus  s;
  gboolean  ok = FALSE;

  if (g->retry > 0)
    g->retry--;
  else if (nv_open ())
    {
      if (g->gpu >= nv_count ())
        g->gpu = 0;
      add_gpu_menu (g);
      ok = nv_status (g->gpu, &s);
    }
  if (!ok && g->retry == 0)
    g->retry = RETRY_TICKS;

  g->load = ok && s.load > 0 ? s.load / 100.0f : 0;
  g->vram = ok && s.mem_total ? (float) ((double) s.mem_used / s.mem_total) : 0;
  g->head = (g->head + 1) % HISTORY;
  g->history[g->head] = g->load;
  set_tip (g, ok ? &s : NULL);
  gtk_widget_queue_draw (g->area);
  return G_SOURCE_CONTINUE;
}

static gboolean
draw (GtkWidget *w, cairo_t *cr, gpointer data)
{
  GpuGraph        *g = data;
  int              h = gtk_widget_get_allocated_height (w);
  int              n = CLAMP (gtk_widget_get_allocated_width (w) - MARGIN - BARS_W, 0, HISTORY);
  const float      bars[2] = { g->load, g->vram };
  cairo_pattern_t *grad;

  cairo_set_source_rgb (cr, COL_BARS[0], COL_BARS[1], COL_BARS[2]);
  for (int i = 0; i < 2; i++)
    cairo_rectangle (cr, MARGIN + i * (BAR_W + BAR_GAP), h - h * bars[i], BAR_W, h * bars[i]);
  cairo_fill (cr);

  grad = cairo_pattern_create_linear (0, h, 0, 0);
  cairo_pattern_add_color_stop_rgb (grad, 0, COL_LOW[0], COL_LOW[1], COL_LOW[2]);
  cairo_pattern_add_color_stop_rgb (grad, 1, COL_HIGH[0], COL_HIGH[1], COL_HIGH[2]);
  cairo_set_source (cr, grad);
  for (int x = 0; x < n; x++)
    {
      int v = (int) roundf (h * g->history[(g->head + 1 + HISTORY - n + x) % HISTORY]);
      if (v > 0)
        cairo_rectangle (cr, MARGIN + BARS_W + x, h - v, 1, v);
    }
  cairo_fill (cr);
  cairo_pattern_destroy (grad);
  return FALSE;
}

static gboolean
query_tooltip (GtkWidget *w, gint x, gint y, gboolean keyboard, GtkTooltip *tooltip, gpointer data)
{
  if (taskman_is_open (((GpuGraph *) data)->taskman))
    return FALSE;
  gtk_tooltip_set_custom (tooltip, ((GpuGraph *) data)->tip);
  return TRUE;
}

static gboolean
button_press (GtkWidget *w, GdkEventButton *event, gpointer data)
{
  if (event->button != 1 || event->type != GDK_BUTTON_PRESS)
    return FALSE;
  taskman_toggle (((GpuGraph *) data)->taskman, event->time);
  return TRUE;
}

static gboolean
size_changed (XfcePanelPlugin *plugin, gint size, gpointer data)
{
  GtkWidget *area = ((GpuGraph *) data)->area;

  if (xfce_panel_plugin_get_orientation (plugin) == GTK_ORIENTATION_HORIZONTAL)
    gtk_widget_set_size_request (area, MARGIN + BARS_W + HISTORY, size);
  else
    gtk_widget_set_size_request (area, size, MAX (size / 2, 24));
  return TRUE;
}

static void
mode_changed (XfcePanelPlugin *plugin, XfcePanelPluginMode mode, gpointer data)
{
  size_changed (plugin, xfce_panel_plugin_get_size (plugin), data);
}

static void
free_data (XfcePanelPlugin *plugin, gpointer data)
{
  GpuGraph *g = data;

  g_source_remove (g->timer);
  taskman_free (g->taskman);
  nv_close ();
  g_object_unref (g->tip);
  g_free (g);
}

static void
construct (XfcePanelPlugin *plugin)
{
  GpuGraph *g = g_new0 (GpuGraph, 1);

  g->plugin = plugin;
  load_config (g);

  g->area = gtk_drawing_area_new ();
  g->tip = g_object_ref_sink (gtk_label_new (NULL));
  gtk_widget_show (g->tip);
  gtk_widget_set_has_tooltip (g->area, TRUE);
  g_signal_connect (g->area, "query-tooltip", G_CALLBACK (query_tooltip), g);
  gtk_container_add (GTK_CONTAINER (plugin), g->area);
  xfce_panel_plugin_add_action_widget (plugin, g->area);
  gtk_widget_add_events (g->area, GDK_BUTTON_PRESS_MASK);
  g_signal_connect (g->area, "button-press-event", G_CALLBACK (button_press), g);
  g_signal_connect (g->area, "draw", G_CALLBACK (draw), g);
  g_signal_connect (plugin, "size-changed", G_CALLBACK (size_changed), g);
  g_signal_connect (plugin, "mode-changed", G_CALLBACK (mode_changed), g);
  g_signal_connect (plugin, "free-data", G_CALLBACK (free_data), g);
  gtk_widget_show (g->area);

  g->taskman = taskman_new (plugin, g->area, TASKMAN_BY_GPU);
  taskman_set_gpu (g->taskman, g->gpu);

  tick (g);
  g->timer = g_timeout_add (INTERVAL_MS, tick, g);
}

XFCE_PANEL_PLUGIN_REGISTER (construct)
