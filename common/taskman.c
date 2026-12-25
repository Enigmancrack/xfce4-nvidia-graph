/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "taskman.h"
#include "nvidia.h"

#include <gdk/gdkx.h>
#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WIDTH       730
#define HEIGHT      520
#define REFRESH_MS  1000
#define FIRST_MS    300         /* CPU load needs two samples, get the second one soon */
#define SLIDE_MS    180
#define FORCE_USEC  (3 * G_USEC_PER_SEC)
#define REOPEN_USEC (G_USEC_PER_SEC / 4)
#define GIB         1073741824.0
#define MIB         1048576.0

enum { COL_KEY, COL_ICON, COL_COUNT, COL_CPU, COL_RAM, COL_GPU, COL_VRAM, N_COLS };
enum { TILE_CPU, TILE_RAM, TILE_GPU, TILE_VRAM, N_TILES };

typedef struct
{
  guint64 start;                /* start time, tells a reused pid from the old one */
  guint64 ticks;
  gchar  *name;
  guint   round;
} Proc;

typedef struct { pid_t pid; guint64 start; } Target;

/* One row: all processes of one application together. */
typedef struct
{
  GtkTreeIter iter;
  GArray     *targets;          /* own processes, the only ones we may end */
  guint       count;
  gdouble     cpu, ram, vram;
  gint        gpu;
  guint       round;
} App;

typedef struct { GtkWidget *box, *title, *value, *bar, *note; } Tile;

struct TaskMan
{
  XfcePanelPlugin *plugin;
  GtkWidget       *attach, *window, *revealer, *view, *button, *hint;
  GtkTreeViewColumn *gpu_col, *vram_col;
  GtkListStore    *store;
  Tile             tile[N_TILES];
  TaskManSort      sort;
  guint            gpu, timer;
  GHashTable      *procs, *apps;
  guint            round;
  guint64          total, idle;         /* previous /proc/stat counters */
  gchar           *armed;               /* app waiting for the second click */
  gchar           *ended;               /* app that was asked to quit */
  gint64           ended_at;
  gint64           lost_focus_at;
  GdkWindow       *previous;            /* window to give the focus back to */
};

/* ---- system readings ---------------------------------------------------- */

gint
sys_cpu_temperature (void)
{
  static const char *drivers[] = { "coretemp", "k10temp", "zenpower", "cpu_thermal", "acpitz" };
  static gchar *path;
  gchar *text = NULL;
  gint   temp = -1;

  /* hwmon numbers change between boots, so look the sensor up by its driver. */
  for (guint d = 0; !path && d < G_N_ELEMENTS (drivers); d++)
    for (int i = 0; !path && i < 64; i++)
      {
        gchar *name = g_strdup_printf ("/sys/class/hwmon/hwmon%d/name", i);
        if (g_file_get_contents (name, &text, NULL, NULL))
          {
            if (!strcmp (g_strchomp (text), drivers[d]))
              path = g_strdup_printf ("/sys/class/hwmon/hwmon%d/temp1_input", i);
            g_clear_pointer (&text, g_free);
          }
        g_free (name);
      }

  if (path && g_file_get_contents (path, &text, NULL, NULL))
    temp = (gint) ((g_ascii_strtoll (text, NULL, 10) + 500) / 1000);
  else
    g_clear_pointer (&path, g_free);
  g_free (text);
  return temp;
}

gboolean
sys_memory (gdouble *used, gdouble *total)
{
  gchar       *text;
  const gchar *t, *a;

  if (!g_file_get_contents ("/proc/meminfo", &text, NULL, NULL))
    return FALSE;
  t = strstr (text, "MemTotal:");
  a = strstr (text, "MemAvailable:");
  if (t && a)
    {
      *total = g_ascii_strtoll (t + strlen ("MemTotal:"), NULL, 10) * 1024.0;
      *used = *total - g_ascii_strtoll (a + strlen ("MemAvailable:"), NULL, 10) * 1024.0;
    }
  g_free (text);
  return t && a;
}

/* Returns the jiffies elapsed on all cores since the last call. */
static guint64
cpu_delta (TaskMan *tm, gdouble *load)
{
  unsigned long long v[8] = { 0 };
  guint64 total = 0, idle, d_total, d_idle;
  FILE   *f = fopen ("/proc/stat", "r");

  *load = 0;
  if (!f)
    return 0;
  if (fscanf (f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3],
              &v[4], &v[5], &v[6], &v[7]) < 4)
    {
      fclose (f);
      return 0;
    }
  fclose (f);
  for (int i = 0; i < 8; i++)
    total += v[i];
  idle = v[3] + v[4];
  d_total = tm->total && total > tm->total ? total - tm->total : 0;
  d_idle = idle > tm->idle ? idle - tm->idle : 0;
  tm->total = total;
  tm->idle = idle;
  if (d_total)
    *load = CLAMP (100.0 * (1.0 - (gdouble) d_idle / d_total), 0, 100);
  return d_total;
}

/* ---- processes ---------------------------------------------------------- */

static void
proc_free (gpointer data)
{
  g_free (((Proc *) data)->name);
  g_free (data);
}

static void
app_free (gpointer data)
{
  g_array_unref (((App *) data)->targets);
  g_free (data);
}

/* Parses /proc/PID/stat. The name may contain spaces and brackets, hence strrchr(). */
static gboolean
read_stat (pid_t pid, gchar **comm, guint64 *ticks, guint64 *start, gboolean *kernel)
{
  gchar  path[64], *text, *open, *close;
  unsigned long long ut, st, begin;
  unsigned int flags;
  gboolean ok = FALSE;

  g_snprintf (path, sizeof path, "/proc/%d/stat", pid);
  if (!g_file_get_contents (path, &text, NULL, NULL))
    return FALSE;
  open = strchr (text, '(');
  close = strrchr (text, ')');
  if (open && close && close > open
      && sscanf (close + 1, " %*c %*d %*d %*d %*d %*d %u %*u %*u %*u %*u %llu %llu"
                 " %*d %*d %*d %*d %*d %*d %llu", &flags, &ut, &st, &begin) == 4)
    {
      *ticks = ut + st;
      *start = begin;
      *kernel = (flags & 0x00200000) != 0;      /* PF_KTHREAD */
      if (comm)
        *comm = g_strndup (open + 1, close - open - 1);
      ok = TRUE;
    }
  g_free (text);
  return ok;
}

/* Name of the script or program run by an interpreter, NULL when there is none. */
static gchar *
script_name (pid_t pid)
{
  gchar  path[64], *text, *name = NULL;
  gsize  len;

  g_snprintf (path, sizeof path, "/proc/%d/cmdline", pid);
  if (!g_file_get_contents (path, &text, &len, NULL))
    return NULL;
  for (gsize i = strlen (text) + 1; i < len; i += strlen (text + i) + 1)
    if (text[i] != '-')
      {
        name = g_path_get_basename (text + i);
        break;
      }
    else if (!strcmp (text + i, "-c") || !strcmp (text + i, "-e"))
      break;                    /* inline code, not a file */
  g_free (text);
  if (name && (!g_utf8_validate (name, -1, NULL) || !isalnum ((guchar) name[0])
               || strlen (name) > 40))
    g_clear_pointer (&name, g_free);
  return name;
}

static gchar *
app_name (pid_t pid, gchar *comm, gboolean kernel)
{
  static const char *interpreters[] = { "python", "perl", "ruby", "node", "java", "bash", "dash",
                                        "sh", "bun", "deno", "mono", NULL };
  gchar path[64], *exe, *name = NULL, *s;

  if (kernel)
    {
      g_free (comm);
      return g_strdup ("Linux kernel");
    }

  g_snprintf (path, sizeof path, "/proc/%d/exe", pid);
  exe = g_file_read_link (path, NULL);          /* fails for other users' processes */
  if (exe)
    {
      if (g_str_has_suffix (exe, " (deleted)"))
        exe[strlen (exe) - strlen (" (deleted)")] = '\0';
      name = g_path_get_basename (exe);
      g_free (exe);
      if (g_str_has_prefix (name, "wine") && g_str_has_suffix (comm, ".exe"))
        {
          g_free (name);
          name = g_strdup (comm);
        }
      for (int i = 0; interpreters[i]; i++)
        {
          gsize n = strlen (interpreters[i]);
          if (!strncmp (name, interpreters[i], n) && !isalpha ((guchar) name[n]) && name[n] != '-')
            {
              s = script_name (pid);
              if (s)
                {
                  g_free (name);
                  name = s;
                }
              break;
            }
        }
      /* Self-updating programs are often stored as ".../versions/1.2.3". */
      if (isdigit ((guchar) name[0]))
        g_clear_pointer (&name, g_free);
    }
  if (name)
    g_free (comm);
  else
    name = comm;
  if (!g_utf8_validate (name, -1, NULL))
    {
      s = g_utf8_make_valid (name, -1);
      g_free (name);
      name = s;
    }
  return name;
}

static gboolean
is_protected (const gchar *key)
{
  static const char *names[] = { "Linux kernel", "systemd", "xfce4-session", "xfce4-panel",
                                 "wrapper-2.0", "xfwm4", "xfsettingsd", "Xorg", "Xwayland",
                                 "dbus-daemon", "dbus-broker", "xfconfd", NULL };
  return g_strv_contains (names, key);
}

static gdouble
process_memory (pid_t pid)
{
  gchar path[64];
  unsigned long resident = 0, shared = 0;
  FILE *f;

  g_snprintf (path, sizeof path, "/proc/%d/statm", pid);
  f = fopen (path, "r");
  if (!f)
    return 0;
  if (fscanf (f, "%*u %lu %lu", &resident, &shared) != 2)
    resident = shared = 0;
  fclose (f);
  /* Shared pages would be counted once per process, so leave them out. */
  return resident > shared ? (gdouble) (resident - shared) * sysconf (_SC_PAGESIZE) : 0;
}

static gboolean
is_stale_proc (gpointer key, gpointer value, gpointer data)
{
  return ((Proc *) value)->round != ((TaskMan *) data)->round;
}

static App *
find_app (TaskMan *tm, const gchar *key)
{
  App *app = g_hash_table_lookup (tm->apps, key);

  if (!app)
    {
      gchar *icon = g_ascii_strdown (key, -1);
      app = g_new0 (App, 1);
      app->targets = g_array_new (FALSE, FALSE, sizeof (Target));
      gtk_list_store_append (tm->store, &app->iter);
      gtk_list_store_set (tm->store, &app->iter, COL_KEY, key, COL_ICON,
                          gtk_icon_theme_has_icon (gtk_icon_theme_get_default (), icon)
                            ? icon : "application-x-executable", -1);
      g_hash_table_insert (tm->apps, g_strdup (key), app);
      g_free (icon);
    }
  if (app->round != tm->round)
    {
      app->round = tm->round;
      app->count = 0;
      app->cpu = app->ram = app->vram = 0;
      app->gpu = -1;
      g_array_set_size (app->targets, 0);
    }
  return app;
}

static gchar *
selected_key (TaskMan *tm)
{
  GtkTreeIter iter;
  gchar      *key = NULL;

  if (gtk_tree_selection_get_selected (gtk_tree_view_get_selection (GTK_TREE_VIEW (tm->view)),
                                       NULL, &iter))
    gtk_tree_model_get (GTK_TREE_MODEL (tm->store), &iter, COL_KEY, &key, -1);
  return key;
}

static void
scan (TaskMan *tm, guint64 elapsed)
{
  gchar *selected, *now_selected;
  GHashTable    *gpu = nv_processes ();
  GDir          *dir = g_dir_open ("/proc", 0, NULL);
  const gchar   *entry;
  GHashTableIter it;
  gpointer       value;

  tm->round++;
  while (dir && (entry = g_dir_read_name (dir)))
    {
      pid_t       pid = isdigit ((guchar) entry[0]) ? atoi (entry) : 0;
      guint64     ticks, start;
      gboolean    kernel;
      gchar      *comm = NULL, path[64];
      Proc       *p;
      App        *app;
      NvProcess  *n;
      struct stat st;

      if (!pid || !read_stat (pid, &comm, &ticks, &start, &kernel))
        continue;

      p = g_hash_table_lookup (tm->procs, GINT_TO_POINTER (pid));
      if (!p || p->start != start)
        {
          p = g_new0 (Proc, 1);
          p->start = start;
          p->ticks = ticks;
          p->name = app_name (pid, comm, kernel);
          g_hash_table_insert (tm->procs, GINT_TO_POINTER (pid), p);
        }
      else
        g_free (comm);
      p->round = tm->round;

      app = find_app (tm, p->name);
      app->count++;
      if (elapsed && ticks > p->ticks)
        app->cpu += 100.0 * (ticks - p->ticks) / elapsed;
      p->ticks = ticks;
      app->ram += process_memory (pid);

      n = g_hash_table_lookup (gpu, GINT_TO_POINTER (pid));
      if (n)
        {
          if (n->load >= 0)
            app->gpu = MIN (MAX (app->gpu, 0) + n->load, 100);
          app->vram += n->mem;
        }

      g_snprintf (path, sizeof path, "/proc/%d", pid);
      if (!kernel && stat (path, &st) == 0 && st.st_uid == getuid ())
        {
          Target t = { pid, start };
          g_array_append_val (app->targets, t);
        }
    }
  if (dir)
    g_dir_close (dir);
  g_hash_table_unref (gpu);

  selected = selected_key (tm);
  g_hash_table_foreach_remove (tm->procs, is_stale_proc, tm);
  g_hash_table_iter_init (&it, tm->apps);
  while (g_hash_table_iter_next (&it, NULL, &value))
    {
      App *app = value;
      if (app->round != tm->round)
        {
          gtk_list_store_remove (tm->store, &app->iter);
          g_hash_table_iter_remove (&it);
        }
      else
        gtk_list_store_set (tm->store, &app->iter, COL_COUNT, app->count, COL_CPU,
                            MIN (app->cpu, 100.0), COL_RAM, app->ram, COL_GPU, app->gpu,
                            COL_VRAM, app->vram, -1);
    }

  /* GTK selects a neighbour when a row disappears. Never let "End task" slip to it. */
  now_selected = selected_key (tm);
  if (g_strcmp0 (selected, now_selected))
    gtk_tree_selection_unselect_all (gtk_tree_view_get_selection (GTK_TREE_VIEW (tm->view)));
  g_free (selected);
  g_free (now_selected);
}

/* ---- ending an application ---------------------------------------------- */

static gboolean
wants_force (TaskMan *tm, const gchar *key)
{
  return key && !g_strcmp0 (key, tm->ended) && g_get_monotonic_time () - tm->ended_at > FORCE_USEC;
}

static void
update_button (TaskMan *tm)
{
  gchar   *key = selected_key (tm), *hint;
  App     *app = key ? g_hash_table_lookup (tm->apps, key) : NULL;
  gboolean can = app && app->targets->len > 0 && !is_protected (key);
  gboolean armed = can && !g_strcmp0 (key, tm->armed);
  gboolean force = can && wants_force (tm, key);

  if (!armed)
    g_clear_pointer (&tm->armed, g_free);

  if (!app)
    hint = g_strdup ("Select an app to end it");
  else if (!can)
    hint = g_strdup ("System process");
  else if (armed)
    hint = g_strdup_printf (app->targets->len == 1 ? "%u process, unsaved work will be lost"
                                                   : "%u processes, unsaved work will be lost",
                            app->targets->len);
  else if (force)
    hint = g_strdup_printf ("%s did not quit", key);
  else
    hint = g_strdup (key);

  gtk_label_set_text (GTK_LABEL (tm->hint), hint);
  gtk_button_set_label (GTK_BUTTON (tm->button), armed ? "Click again to confirm"
                                                 : force ? "Force quit" : "End task");
  gtk_widget_set_sensitive (tm->button, can);
  if (armed)
    gtk_style_context_add_class (gtk_widget_get_style_context (tm->button), "armed");
  else
    gtk_style_context_remove_class (gtk_widget_get_style_context (tm->button), "armed");
  g_free (hint);
  g_free (key);
}

static void
end_clicked (GtkButton *button, gpointer data)
{
  TaskMan *tm = data;
  gchar   *key = selected_key (tm);
  App     *app = key ? g_hash_table_lookup (tm->apps, key) : NULL;

  if (app && !is_protected (key))
    {
      if (g_strcmp0 (key, tm->armed))
        {
          g_free (tm->armed);
          tm->armed = g_strdup (key);
        }
      else
        {
          int sig = wants_force (tm, key) ? SIGKILL : SIGTERM;
          for (guint i = 0; i < app->targets->len; i++)
            {
              Target  *t = &g_array_index (app->targets, Target, i);
              guint64  ticks, start;
              gboolean kernel;
              if (read_stat (t->pid, NULL, &ticks, &start, &kernel) && start == t->start)
                kill (t->pid, sig);
            }
          g_clear_pointer (&tm->armed, g_free);
          g_free (tm->ended);
          tm->ended = g_strdup (key);
          tm->ended_at = g_get_monotonic_time ();
        }
    }
  g_free (key);
  update_button (tm);
}

static void
selection_changed (GtkTreeSelection *selection, gpointer data)
{
  update_button (data);
}

/* ---- refresh ------------------------------------------------------------ */

static void
set_tile (Tile *t, gdouble percent, const gchar *value, const gchar *note)
{
  gtk_label_set_text (GTK_LABEL (t->value), value);
  gtk_label_set_text (GTK_LABEL (t->note), note);
  gtk_progress_bar_set_fraction (GTK_PROGRESS_BAR (t->bar), CLAMP (percent / 100.0, 0, 1));
}

static void
set_percent (Tile *t, gdouble percent, gint temp)
{
  gchar *value = percent < 0 ? g_strdup ("n/a") : g_strdup_printf ("%.0f%%", percent);
  gchar *note = temp < 0 ? g_strdup ("") : g_strdup_printf ("%d °C", temp);

  set_tile (t, percent, value, note);
  g_free (value);
  g_free (note);
}

static void
set_memory (Tile *t, gdouble used, gdouble total)
{
  gchar *value = total > 0 ? g_strdup_printf ("%.1f GiB", used / GIB) : g_strdup ("n/a");
  gchar *note = total > 0 ? g_strdup_printf ("of %.1f", total / GIB) : g_strdup ("");

  set_tile (t, total > 0 ? 100.0 * used / total : 0, value, note);
  g_free (value);
  g_free (note);
}

static void
refresh (TaskMan *tm)
{
  gdouble  load, used = 0, total = 0;
  guint64  elapsed = cpu_delta (tm, &load);
  gboolean gpu = nv_open ();
  NvStatus s;

  set_percent (&tm->tile[TILE_CPU], load, sys_cpu_temperature ());
  sys_memory (&used, &total);
  set_memory (&tm->tile[TILE_RAM], used, total);

  if (gpu)
    {
      if (tm->gpu >= nv_count ())
        tm->gpu = 0;
      gpu = nv_status (tm->gpu, &s);
    }
  if (gpu)
    {
      set_percent (&tm->tile[TILE_GPU], s.load, s.temp);
      set_memory (&tm->tile[TILE_VRAM], s.mem_used, s.mem_total);
      gtk_widget_set_tooltip_text (tm->tile[TILE_GPU].box, nv_name (tm->gpu));
    }
  gtk_widget_set_visible (tm->tile[TILE_GPU].box, gpu);
  gtk_widget_set_visible (tm->tile[TILE_VRAM].box, gpu);
  gtk_tree_view_column_set_visible (tm->gpu_col, gpu);
  gtk_tree_view_column_set_visible (tm->vram_col, gpu);

  scan (tm, elapsed);
  update_button (tm);
}

static gboolean
on_timer (gpointer data)
{
  refresh (data);
  return G_SOURCE_CONTINUE;
}

static void
scroll_to_top (TaskMan *tm)
{
  gtk_adjustment_set_value (gtk_scrollable_get_vadjustment (GTK_SCROLLABLE (tm->view)), 0);
}

static gboolean
on_first (gpointer data)
{
  TaskMan *tm = data;

  refresh (tm);
  scroll_to_top (tm);
  tm->timer = g_timeout_add (REFRESH_MS, on_timer, tm);
  return G_SOURCE_REMOVE;
}

/* ---- window ------------------------------------------------------------- */

static void
hide (TaskMan *tm, gboolean restore_focus)
{
  if (!gtk_widget_get_visible (tm->window))
    return;
  if (tm->timer)
    g_source_remove (tm->timer);
  tm->timer = 0;
  g_clear_pointer (&tm->armed, g_free);
  g_clear_pointer (&tm->ended, g_free);
  gtk_widget_hide (tm->window);
  gtk_revealer_set_reveal_child (GTK_REVEALER (tm->revealer), FALSE);
  xfce_panel_plugin_block_autohide (tm->plugin, FALSE);
  if (tm->sort == TASKMAN_BY_CPU)
    nv_close ();
  if (tm->previous && restore_focus)
    {
      gdk_x11_display_error_trap_push (gdk_window_get_display (tm->previous));
      gdk_window_focus (tm->previous, gtk_get_current_event_time ());
      gdk_x11_display_error_trap_pop_ignored (gdk_window_get_display (tm->previous));
    }
  g_clear_object (&tm->previous);
}

void
taskman_toggle (TaskMan *tm, guint32 event_time)
{
  gint x = 0, y = 0;

  if (gtk_widget_get_visible (tm->window))
    {
      hide (tm, TRUE);
      return;
    }
  /* The same click may have just closed the window by taking its focus. */
  if (g_get_monotonic_time () - tm->lost_focus_at < REOPEN_USEC)
    return;

  tm->total = 0;                /* the load since the last opening is not interesting */
  g_hash_table_remove_all (tm->procs);
  gtk_tree_selection_unselect_all (gtk_tree_view_get_selection (GTK_TREE_VIEW (tm->view)));
  refresh (tm);

  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  if (GDK_IS_X11_SCREEN (gtk_widget_get_screen (tm->attach)))
    tm->previous = gdk_screen_get_active_window (gtk_widget_get_screen (tm->attach));
  G_GNUC_END_IGNORE_DEPRECATIONS

  xfce_panel_plugin_block_autohide (tm->plugin, TRUE);
  gtk_window_set_screen (GTK_WINDOW (tm->window), gtk_widget_get_screen (tm->attach));
  xfce_panel_plugin_position_widget (tm->plugin, tm->window, tm->attach, &x, &y);
  gtk_window_move (GTK_WINDOW (tm->window), x, y);
  gtk_window_present_with_time (GTK_WINDOW (tm->window), event_time);
  gtk_widget_grab_focus (tm->view);
  gtk_window_move (GTK_WINDOW (tm->window), x, y);
  gtk_revealer_set_reveal_child (GTK_REVEALER (tm->revealer), TRUE);
  tm->timer = g_timeout_add (FIRST_MS, on_first, tm);
  /* The graph has no tooltip while the window is open; make GTK ask again. */
  gtk_tooltip_trigger_tooltip_query (gtk_widget_get_display (tm->attach));
}

gboolean
taskman_is_open (TaskMan *tm)
{
  return gtk_widget_get_visible (tm->window);
}

static gboolean
on_focus_out (GtkWidget *w, GdkEventFocus *event, gpointer data)
{
  if (gtk_widget_get_visible (w))
    {
      hide (data, FALSE);
      ((TaskMan *) data)->lost_focus_at = g_get_monotonic_time ();
    }
  return FALSE;
}

static gboolean
on_key (GtkWidget *w, GdkEventKey *event, gpointer data)
{
  if (event->keyval != GDK_KEY_Escape)
    return FALSE;
  hide (data, TRUE);
  return TRUE;
}

/* The slide-in needs a transparent window. */
static gboolean
on_draw (GtkWidget *w, cairo_t *cr, gpointer data)
{
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0, 0, 0, gdk_screen_is_composited (gtk_widget_get_screen (w)) ? 0 : 1);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
  return FALSE;
}

static void
render_name (GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model,
             GtkTreeIter *iter, gpointer data)
{
  gchar *key, *markup;
  guint  count;

  gtk_tree_model_get (model, iter, COL_KEY, &key, COL_COUNT, &count, -1);
  markup = count > 1 ? g_markup_printf_escaped ("%s <span alpha='55%%'>(%u)</span>", key, count)
                     : g_markup_escape_text (key, -1);
  g_object_set (cell, "markup", markup, NULL);
  g_free (markup);
  g_free (key);
}

/* Number with a background that gets stronger with the share of the resource. */
static void
render_number (GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model,
               GtkTreeIter *iter, gpointer data)
{
  int      column = GPOINTER_TO_INT (data);
  gdouble  v = 0, heat;
  gint     load;
  gboolean gpu = column == COL_GPU || column == COL_VRAM;
  GdkRGBA  c = { gpu ? 0.25 : 0.10, gpu ? 0.80 : 0.55, gpu ? 0.20 : 1.00, 0 };
  gchar   *text;

  if (column == COL_GPU)
    {
      gtk_tree_model_get (model, iter, column, &load, -1);
      v = load;
    }
  else
    gtk_tree_model_get (model, iter, column, &v, -1);

  if (column == COL_CPU || column == COL_GPU)
    {
      heat = v / 50.0;
      text = v < 0.05 ? g_strdup (v < 0 ? "" : "0%")
                      : g_strdup_printf (column == COL_CPU ? "%.1f%%" : "%.0f%%", v);
    }
  else
    {
      heat = v / (column == COL_RAM ? 4 * GIB : 2 * GIB);
      text = v <= 0 ? g_strdup ("") : v >= GIB ? g_strdup_printf ("%.1f GiB", v / GIB)
                                               : g_strdup_printf ("%.0f MiB", v / MIB);
    }
  c.alpha = 0.55 * CLAMP (heat, 0, 1);
  g_object_set (cell, "text", text, "cell-background-rgba", &c, NULL);
  g_free (text);
}

static gdouble
number_at (GtkTreeModel *model, GtkTreeIter *iter, int column)
{
  gdouble v;
  gint    load;

  if (column != COL_GPU)
    {
      gtk_tree_model_get (model, iter, column, &v, -1);
      return v;
    }
  gtk_tree_model_get (model, iter, column, &load, -1);
  return load;
}

/* Largest first, because that is what the first click on a header should give. */
static gint
compare_numbers (GtkTreeModel *model, GtkTreeIter *a, GtkTreeIter *b, gpointer data)
{
  static const int order[] = { -1, COL_VRAM, COL_CPU, COL_RAM };

  for (guint i = 0; i < G_N_ELEMENTS (order); i++)
    {
      int     column = i ? order[i] : GPOINTER_TO_INT (data);
      gdouble x = number_at (model, a, column), y = number_at (model, b, column);
      if (x != y)
        return x > y ? -1 : 1;
    }
  return 0;
}

static GtkTreeViewColumn *
add_number (TaskMan *tm, const gchar *title, int column)
{
  GtkCellRenderer   *cell = gtk_cell_renderer_text_new ();
  GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes (title, cell, NULL);

  g_object_set (cell, "xalign", 1.0f, "xpad", 8, "ypad", 5, NULL);
  gtk_tree_view_column_set_cell_data_func (col, cell, render_number, GINT_TO_POINTER (column),
                                           NULL);
  gtk_tree_view_column_set_sizing (col, GTK_TREE_VIEW_COLUMN_FIXED);
  gtk_tree_view_column_set_fixed_width (col, 78);
  gtk_tree_view_column_set_alignment (col, 1.0f);
  gtk_tree_sortable_set_sort_func (GTK_TREE_SORTABLE (tm->store), column, compare_numbers,
                                   GINT_TO_POINTER (column), NULL);
  gtk_tree_view_column_set_sort_column_id (col, column);
  gtk_tree_view_append_column (GTK_TREE_VIEW (tm->view), col);
  return col;
}

static void
build_tile (Tile *t, GtkWidget *row, const gchar *title, const gchar *style)
{
  GtkWidget *line = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);

  t->box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 3);
  t->title = gtk_label_new (title);
  t->note = gtk_label_new (NULL);
  t->value = gtk_label_new (NULL);
  t->bar = gtk_progress_bar_new ();
  gtk_label_set_xalign (GTK_LABEL (t->value), 0);
  gtk_box_pack_start (GTK_BOX (line), t->title, FALSE, FALSE, 0);
  gtk_box_pack_end (GTK_BOX (line), t->note, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (t->box), line, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (t->box), t->value, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (t->box), t->bar, FALSE, FALSE, 0);
  gtk_style_context_add_class (gtk_widget_get_style_context (t->box), "tile");
  gtk_style_context_add_class (gtk_widget_get_style_context (t->box), style);
  gtk_style_context_add_class (gtk_widget_get_style_context (t->title), "caption");
  gtk_style_context_add_class (gtk_widget_get_style_context (t->note), "caption");
  gtk_style_context_add_class (gtk_widget_get_style_context (t->value), "value");
  gtk_box_pack_start (GTK_BOX (row), t->box, TRUE, TRUE, 0);
  gtk_widget_show_all (t->box);
  gtk_widget_set_no_show_all (t->box, TRUE);
}

static const gchar css[] =
  "#taskman { background: none; }"
  "#taskman .panel { background: #0d0d10; color: #f2f2f2; border: 1px solid #3a3a40;"
  "  border-radius: 8px; padding: 12px; }"
  "#taskman label { color: #f2f2f2; }"
  "#taskman .tile { background: #1a1a1f; border-radius: 6px; padding: 8px 10px; }"
  "#taskman .tile trough, #taskman .tile progress { min-width: 0; }"
  "#taskman .caption { color: #a5a5ae; font-size: 85%; }"
  "#taskman .value { font-size: 135%; font-weight: bold; }"
  "#taskman progressbar trough { min-height: 4px; background: #2c2c33; border: none;"
  "  border-radius: 2px; }"
  "#taskman progressbar progress { min-height: 4px; border: none; border-radius: 2px; }"
  "#taskman .cpu progressbar progress { background: #1f9bff; }"
  "#taskman .gpu progressbar progress { background: #4fd12b; }"
  "#taskman scrolledwindow { border: none; background: #0d0d10; }"
  "#taskman treeview.view { background-color: #0d0d10; color: #f2f2f2; }"
  "#taskman treeview.view:hover { background-color: #1a1a1f; }"
  "#taskman treeview.view:selected { background-color: #34343d; color: #ffffff; }"
  "#taskman treeview.view header button { background: #0d0d10; color: #a5a5ae; border: none;"
  "  border-bottom: 1px solid #2c2c33; box-shadow: none; padding: 4px 8px; }"
  "#taskman treeview.view header button:hover { color: #ffffff; }"
  "#taskman button.end { background: #2c2c33; color: #f2f2f2; border: none; box-shadow: none;"
  "  text-shadow: none; border-radius: 6px; padding: 6px 14px; }"
  "#taskman button.end:hover { background: #3a3a44; }"
  "#taskman button.end:disabled, #taskman button.end:disabled label { color: #6c6c75; }"
  "#taskman button.end.armed { background: #c62f2f; }";

static void
add_class (GtkWidget *w, const gchar *name)
{
  gtk_style_context_add_class (gtk_widget_get_style_context (w), name);
}

TaskMan *
taskman_new (XfcePanelPlugin *plugin, GtkWidget *attach, TaskManSort sort)
{
  static gboolean    styled;
  TaskMan           *tm = g_new0 (TaskMan, 1);
  GtkWidget         *panel, *row, *scroll, *footer;
  GtkCellRenderer   *cell;
  GtkTreeViewColumn *col;
  GdkVisual         *visual;

  tm->plugin = plugin;
  tm->attach = attach;
  tm->sort = sort;
  tm->procs = g_hash_table_new_full (NULL, NULL, NULL, proc_free);
  tm->apps = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, app_free);
  tm->store = gtk_list_store_new (N_COLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT, G_TYPE_DOUBLE,
                                  G_TYPE_DOUBLE, G_TYPE_INT, G_TYPE_DOUBLE);

  if (!styled)
    {
      GtkCssProvider *provider = gtk_css_provider_new ();
      gtk_css_provider_load_from_data (provider, css, -1, NULL);
      gtk_style_context_add_provider_for_screen (gdk_screen_get_default (),
                                                 GTK_STYLE_PROVIDER (provider),
                                                 GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
      g_object_unref (provider);
      styled = TRUE;
    }

  tm->window = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  gtk_widget_set_name (tm->window, "taskman");
  gtk_window_set_title (GTK_WINDOW (tm->window), "Task manager");
  gtk_window_set_decorated (GTK_WINDOW (tm->window), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (tm->window), FALSE);
  gtk_window_set_skip_taskbar_hint (GTK_WINDOW (tm->window), TRUE);
  gtk_window_set_skip_pager_hint (GTK_WINDOW (tm->window), TRUE);
  gtk_window_set_keep_above (GTK_WINDOW (tm->window), TRUE);
  gtk_window_stick (GTK_WINDOW (tm->window));
  gtk_widget_set_size_request (tm->window, WIDTH, HEIGHT);
  gtk_widget_set_app_paintable (tm->window, TRUE);
  visual = gdk_screen_get_rgba_visual (gtk_widget_get_screen (tm->window));
  if (visual)
    gtk_widget_set_visual (tm->window, visual);
  g_signal_connect (tm->window, "draw", G_CALLBACK (on_draw), tm);
  g_signal_connect (tm->window, "focus-out-event", G_CALLBACK (on_focus_out), tm);
  g_signal_connect (tm->window, "key-press-event", G_CALLBACK (on_key), tm);
  g_signal_connect (tm->window, "delete-event", G_CALLBACK (gtk_widget_hide_on_delete), NULL);

  tm->revealer = gtk_revealer_new ();
  gtk_revealer_set_transition_duration (GTK_REVEALER (tm->revealer), SLIDE_MS);
  gtk_revealer_set_transition_type (GTK_REVEALER (tm->revealer),
                                    GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
  gtk_widget_set_valign (tm->revealer, GTK_ALIGN_START);
  gtk_container_add (GTK_CONTAINER (tm->window), tm->revealer);

  panel = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_size_request (panel, WIDTH, HEIGHT);
  add_class (panel, "panel");
  gtk_container_add (GTK_CONTAINER (tm->revealer), panel);

  row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_set_homogeneous (GTK_BOX (row), TRUE);
  build_tile (&tm->tile[TILE_CPU], row, "CPU", "cpu");
  build_tile (&tm->tile[TILE_RAM], row, "RAM", "cpu");
  build_tile (&tm->tile[TILE_GPU], row, "GPU", "gpu");
  build_tile (&tm->tile[TILE_VRAM], row, "VRAM", "gpu");
  gtk_box_pack_start (GTK_BOX (panel), row, FALSE, FALSE, 0);

  tm->view = gtk_tree_view_new_with_model (GTK_TREE_MODEL (tm->store));
  gtk_tree_view_set_enable_search (GTK_TREE_VIEW (tm->view), FALSE);
  col = gtk_tree_view_column_new ();
  gtk_tree_view_column_set_title (col, "App");
  cell = gtk_cell_renderer_pixbuf_new ();
  g_object_set (cell, "xpad", 4, NULL);
  gtk_tree_view_column_pack_start (col, cell, FALSE);
  gtk_tree_view_column_add_attribute (col, cell, "icon-name", COL_ICON);
  cell = gtk_cell_renderer_text_new ();
  g_object_set (cell, "ellipsize", PANGO_ELLIPSIZE_END, "xpad", 4, NULL);
  gtk_tree_view_column_pack_start (col, cell, TRUE);
  gtk_tree_view_column_set_cell_data_func (col, cell, render_name, NULL, NULL);
  gtk_tree_view_column_set_sizing (col, GTK_TREE_VIEW_COLUMN_FIXED);
  gtk_tree_view_column_set_fixed_width (col, 160);   /* long names must not widen the window */
  gtk_tree_view_column_set_expand (col, TRUE);
  gtk_tree_view_column_set_sort_column_id (col, COL_KEY);
  gtk_tree_view_append_column (GTK_TREE_VIEW (tm->view), col);
  add_number (tm, "CPU", COL_CPU);
  add_number (tm, "RAM", COL_RAM);
  tm->gpu_col = add_number (tm, "GPU", COL_GPU);
  tm->vram_col = add_number (tm, "VRAM", COL_VRAM);
  gtk_tree_sortable_set_sort_column_id (GTK_TREE_SORTABLE (tm->store),
                                        sort == TASKMAN_BY_GPU ? COL_GPU : COL_CPU,
                                        GTK_SORT_ASCENDING);

  scroll = gtk_scrolled_window_new (NULL, NULL);
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll), GTK_POLICY_NEVER,
                                  GTK_POLICY_AUTOMATIC);
  gtk_container_add (GTK_CONTAINER (scroll), tm->view);
  gtk_box_pack_start (GTK_BOX (panel), scroll, TRUE, TRUE, 0);

  footer = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  tm->hint = gtk_label_new (NULL);
  gtk_label_set_ellipsize (GTK_LABEL (tm->hint), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign (GTK_LABEL (tm->hint), 0);
  add_class (tm->hint, "caption");
  tm->button = gtk_button_new_with_label ("End task");
  add_class (tm->button, "end");
  g_signal_connect (tm->button, "clicked", G_CALLBACK (end_clicked), tm);
  gtk_box_pack_start (GTK_BOX (footer), tm->hint, TRUE, TRUE, 0);
  gtk_box_pack_end (GTK_BOX (footer), tm->button, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (panel), footer, FALSE, FALSE, 0);

  g_signal_connect (gtk_tree_view_get_selection (GTK_TREE_VIEW (tm->view)), "changed",
                    G_CALLBACK (selection_changed), tm);
  gtk_widget_show_all (tm->revealer);
  return tm;
}

void
taskman_set_gpu (TaskMan *tm, guint gpu)
{
  tm->gpu = gpu;
}

void
taskman_free (TaskMan *tm)
{
  if (!tm)
    return;
  hide (tm, FALSE);
  gtk_widget_destroy (tm->window);
  g_object_unref (tm->store);
  g_hash_table_unref (tm->apps);
  g_hash_table_unref (tm->procs);
  g_free (tm->armed);
  g_free (tm->ended);
  g_free (tm);
}
