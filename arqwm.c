/*
 * arqwm - a small stacking Wayland compositor in the style of Windows/Plasma, wlroots 0.20.
 * Titlebars, floating windows, status pills, volume OSD, snap tiles, animations, and app launcher.
 * Based on tinywl (CC0).
 */
#define _GNU_SOURCE	/* strcasestr */
#include <cairo.h>
#include <dirent.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

#define MAX_APPS  512
#define TERMINAL  "foot"	/* overridden by $TERMINAL */
#define SNAP_EDGE 24
#define SNAP_CORNER 64
#define ANIM_DURATION_MS 180
#define ANIM_TICK_MS 16

/* --- configuration from ~/.config/arqwm/config --- */

static const char default_config[] =
"# arqwm - auto-reloads on save and appends new options; manual reload: Alt+Shift+R or Super+Shift+R\n"
"\n"
"# --- Wallpaper (PNG) ---\n"
"wallpaper       = \n"
"wallpaper_alpha = 1.0\n"
"\n"
"# --- Opacity (0.0 - 1.0) ---\n"
"desktop_alpha   = 1.0\n"
"title_alpha     = 1.0\n"
"panel_alpha     = 0.95\n"
"pill_alpha      = 0.92\n"
"\n"
"# --- Geometry & Dimensions ---\n"
"radius          = 12\n"
"panel_radius    = 14\n"
"border          = 4\n"
"title_height    = 30\n"
"button_width    = 34\n"
"corner_grab     = 14\n"
"top_height      = 38\n"
"pill_width      = 72\n"
"stats_width     = 168\n"
"pill_height     = 26\n"
"pill_gap        = 8\n"
"pill_margin     = 8\n"
"switcher_width  = 420\n"
"launcher_width  = 480\n"
"search_height   = 44\n"
"row_height      = 30\n"
"rows            = 10\n"
"cascade_step    = 30\n"
"\n"
"# --- Fonts & Formatting ---\n"
"font            = sans-serif\n"
"font_size       = 13\n"
"pill_font_size  = 12\n"
"clock_format    = %H:%M\n"
"show_stats      = 1\n"
"\n"
"# --- Keyboard & Pointer ---\n"
"repeat_rate     = 25\n"
"repeat_delay    = 600\n"
"cursor_size     = 24\n"
"\n"
"# --- Colors (#RRGGBB or #RRGGBBAA) ---\n"
"desktop         = #121213\n"
"title           = #212123\n"
"title_focus     = #333336\n"
"accent          = #4d4d52\n"
"panel           = #262629\n"
"panel_border    = #3a3a3f\n"
"search_bg       = #121213\n"
"text            = #f2f2f2\n"
"text_dim        = #9a9aa0\n"
"pill_text       = #f2f2f2\n"
"btn_close       = #e05a5a\n"
"btn_other       = #d4d4d8\n"
"btn_hover_bg    = #ffffff22\n"
"btn_close_hover = #ff7b7b\n"
"btn_other_hover = #ffffff\n"
"\n"
"# --- Environment variables for launched applications ---\n"
"env.GTK_THEME = Adwaita:dark\n"
"env.QT_QPA_PLATFORMTHEME = kde\n"
"env.XKB_DEFAULT_LAYOUT = us\n"
"env.TERMINAL = foot\n";

static const struct { const char *key; const char *desc; } help_bindings[] = {
	{ "Super / Space",        "Toggle application launcher" },
	{ "Super + D",            "Toggle application launcher" },
	{ "Super + T",            "Launch terminal" },
	{ "Super + H",            "Toggle this shortcuts help" },
	{ "Print / Super + S",    "Save PNG screenshot to ~/Pictures" },
	{ "Audio Up/Down/Mute",   "Adjust volume and show OSD" },
	{ "Drag Corner / Top",    "Snap to 1/4 tile or fullscreen" },
	{ "Alt/Super + Tab",      "Switch windows (Shift = reverse)" },
	{ "Alt/Super + Up",       "Maximize focused window" },
	{ "Alt/Super + Down",     "Restore or minimize focused window" },
	{ "Alt/Super + F4",       "Close focused window" },
	{ "Alt/Super+Shift+R",    "Reload configuration" },
	{ "Alt/Super+Shift+E",    "Exit compositor" },
	{ "Alt/Super + LMB/RMB",  "Move / resize window" },
	{ "Esc",                  "Close launcher, switcher, or help" },
};

static int cfg_radius, cfg_panel_radius, cfg_border, cfg_title, cfg_btn_w,
cfg_corner, cfg_top_h, cfg_pill_w, cfg_stats_w, cfg_pill_h,
cfg_pill_gap, cfg_pill_margin, cfg_switch_w, cfg_launch_w,
cfg_search_h, cfg_row_h, cfg_rows, cfg_cascade,
cfg_font_size, cfg_pill_font_size, cfg_show_stats,
cfg_repeat_rate, cfg_repeat_delay, cfg_cursor_size;

static float cfg_desktop_alpha, cfg_wallpaper_alpha, cfg_title_alpha,
cfg_panel_alpha, cfg_pill_alpha;

static char cfg_font[128] = "sans-serif";
static char cfg_clock_fmt[64] = "%H:%M";
static char cfg_wallpaper[1024] = "";

static float col_desktop[4], col_normal[4], col_focus[4], col_accent[4],
col_panel[4], col_panel_border[4], col_search_bg[4],
col_text[4], col_text_dim[4], col_pill_text[4],
col_btn_close[4], col_btn_other[4],
col_btn_hover_bg[4], col_btn_close_hover[4], col_btn_other_hover[4];

static const struct { const char *key; int *value, min, max; } int_keys[] = {
	{ "radius",         &cfg_radius,         0, 32 },
	{ "panel_radius",   &cfg_panel_radius,   0, 32 },
	{ "border",         &cfg_border,         1, 24 },
	{ "title_height",   &cfg_title,         18, 72 },
	{ "button_width",   &cfg_btn_w,         16, 64 },
	{ "corner_grab",    &cfg_corner,         4, 40 },
	{ "top_height",     &cfg_top_h,         20, 80 },
	{ "pill_width",     &cfg_pill_w,        40, 200 },
	{ "stats_width",    &cfg_stats_w,       80, 320 },
	{ "pill_height",    &cfg_pill_h,        16, 60 },
	{ "pill_gap",       &cfg_pill_gap,       0, 40 },
	{ "pill_margin",    &cfg_pill_margin,    0, 60 },
	{ "switcher_width", &cfg_switch_w,     240, 900 },
	{ "launcher_width", &cfg_launch_w,     260, 900 },
	{ "search_height",  &cfg_search_h,      28, 80 },
	{ "row_height",     &cfg_row_h,         20, 60 },
	{ "rows",           &cfg_rows,           3, 25 },
	{ "cascade_step",   &cfg_cascade,        0, 80 },
	{ "font_size",      &cfg_font_size,      8, 32 },
	{ "pill_font_size", &cfg_pill_font_size, 8, 28 },
	{ "show_stats",     &cfg_show_stats,     0, 1 },
	{ "repeat_rate",    &cfg_repeat_rate,    1, 100 },
	{ "repeat_delay",   &cfg_repeat_delay, 100, 2000 },
	{ "cursor_size",    &cfg_cursor_size,   12, 64 },
};

static const struct { const char *key; float *value; } float_keys[] = {
	{ "desktop_alpha",   &cfg_desktop_alpha },
	{ "wallpaper_alpha", &cfg_wallpaper_alpha },
	{ "title_alpha",     &cfg_title_alpha },
	{ "panel_alpha",     &cfg_panel_alpha },
	{ "pill_alpha",      &cfg_pill_alpha },
};

static const struct { const char *key; float *value; } color_keys[] = {
	{ "desktop",         col_desktop },
	{ "title",           col_normal },
	{ "title_focus",     col_focus },
	{ "accent",          col_accent },
	{ "panel",           col_panel },
	{ "panel_border",    col_panel_border },
	{ "search_bg",       col_search_bg },
	{ "text",            col_text },
	{ "text_dim",        col_text_dim },
	{ "pill_text",       col_pill_text },
	{ "btn_close",       col_btn_close },
	{ "btn_other",       col_btn_other },
	{ "btn_hover_bg",    col_btn_hover_bg },
	{ "btn_close_hover", col_btn_close_hover },
	{ "btn_other_hover", col_btn_other_hover },
};

static char *trim(char *s) {
	while (*s == ' ' || *s == '\t') s++;
	char *end = s + strlen(s);
	while (end > s && strchr(" \t\r\n", end[-1])) *--end = '\0';
	return s;
}

static void config_line(char *line) {
	line = trim(line);
	char *eq = strchr(line, '=');
	if (line[0] == '#' || !eq) return;	/* '#' only at start of line = comment */
		*eq = '\0';
	char *key = trim(line), *val = trim(eq + 1);
	if (!strncmp(key, "env.", 4)) {
		setenv(key + 4, val, 1);
		return;
	}
	if (!strcmp(key, "font")) {
		snprintf(cfg_font, sizeof(cfg_font), "%s", val);
		return;
	}
	if (!strcmp(key, "clock_format")) {
		snprintf(cfg_clock_fmt, sizeof(cfg_clock_fmt), "%s", val);
		return;
	}
	if (!strcmp(key, "wallpaper")) {
		snprintf(cfg_wallpaper, sizeof(cfg_wallpaper), "%s", val);
		return;
	}
	for (size_t i = 0; i < sizeof(int_keys) / sizeof(int_keys[0]); i++) {
		if (strcmp(key, int_keys[i].key)) continue;
		int v = atoi(val);
		v = v < int_keys[i].min ? int_keys[i].min : v;
		*int_keys[i].value = v > int_keys[i].max ? int_keys[i].max : v;
		return;
	}
	for (size_t i = 0; i < sizeof(float_keys) / sizeof(float_keys[0]); i++) {
		if (strcmp(key, float_keys[i].key)) continue;
		float v = strtof(val, NULL);
		if (v < 0.f) v = 0.f;
		if (v > 1.f) v = 1.f;
		*float_keys[i].value = v;
		return;
	}
	for (size_t i = 0; i < sizeof(color_keys) / sizeof(color_keys[0]); i++) {
		if (strcmp(key, color_keys[i].key)) continue;
		unsigned r, g, b, a = 255;
		int n = sscanf(val, "#%2x%2x%2x%2x", &r, &g, &b, &a);
		if (n != 3 && n != 4) continue;
		float *c = color_keys[i].value;
		c[0] = r / 255.f;
		c[1] = g / 255.f;
		c[2] = b / 255.f;
		c[3] = a / 255.f;
		return;
	}
}

static bool get_config_dir_and_path(char *dir, size_t dir_sz, char *path, size_t path_sz) {
	const char *home = getenv("HOME"), *xdg = getenv("XDG_CONFIG_HOME");
	if (!home || !*home) return false;
	if (xdg && *xdg) snprintf(dir, dir_sz, "%s/arqwm", xdg);
	else snprintf(dir, dir_sz, "%s/.config/arqwm", home);
	snprintf(path, path_sz, "%s/config", dir);
	return true;
}

static bool file_has_key(const char *path, const char *target_key) {
	FILE *f = fopen(path, "r");
	if (!f) return false;
	char line[1024];
	bool found = false;
	while (fgets(line, sizeof(line), f)) {
		char *t = trim(line);
		if (t[0] == '#' || !*t) continue;
		char *eq = strchr(t, '=');
		if (!eq) continue;
		*eq = '\0';
		if (!strcmp(trim(t), target_key)) {
			found = true;
			break;
		}
	}
	fclose(f);
	return found;
}

/* Appends any missing keys from default_config to an existing user config file */
static void sync_config_file(const char *path) {
	FILE *check = fopen(path, "r");
	if (!check) return;
	fclose(check);

	char copy[sizeof(default_config)];
	memcpy(copy, default_config, sizeof(copy));

	char *lines[512];
	int nlines = 0;
	for (char *p = copy; *p && nlines < 512; ) {
		lines[nlines++] = p;
		char *nl = strchr(p, '\n');
		if (!nl) break;
		*nl = '\0';
		p = nl + 1;
	}

	bool header_printed = false;
	FILE *out = NULL;
	for (int i = 0; i < nlines; i++) {
		char buf[1024];
		snprintf(buf, sizeof(buf), "%s", lines[i]);
		char *t = trim(buf);
		if (!*t || t[0] == '#') continue;
		char *eq = strchr(t, '=');
		if (!eq) continue;
		*eq = '\0';
		char *key = trim(t);
		if (file_has_key(path, key)) continue;

		if (!out) {
			out = fopen(path, "a");
			if (!out) return;
		}
		if (!header_printed) {
			fprintf(out, "\n# --- New options added automatically ---\n");
			header_printed = true;
		}
		if (i > 0) {
			char prev_buf[1024];
			snprintf(prev_buf, sizeof(prev_buf), "%s", lines[i - 1]);
			char *pt = trim(prev_buf);
			if (pt[0] == '#') fprintf(out, "%s\n", pt);
		}
		fprintf(out, "%s\n", lines[i]);
		wlr_log(WLR_INFO, "ARQ added new option to config: %s", key);
	}
	if (out) fclose(out);
}

static void load_config(void) {
	snprintf(cfg_font, sizeof(cfg_font), "sans-serif");
	snprintf(cfg_clock_fmt, sizeof(cfg_clock_fmt), "%%H:%%M");
	cfg_wallpaper[0] = '\0';

	/* load defaults first, then override with user config */
	char defaults[sizeof(default_config)];
	memcpy(defaults, default_config, sizeof(defaults));
	for (char *l = strtok(defaults, "\n"); l; l = strtok(NULL, "\n")) {
		config_line(l);
	}

	char dir[960], path[1024];
	if (!get_config_dir_and_path(dir, sizeof(dir), path, sizeof(path))) return;

	const char *home = getenv("HOME"), *xdg = getenv("XDG_CONFIG_HOME");
	if (xdg && *xdg) {
		char base[900];
		snprintf(base, sizeof(base), "%s", xdg);
		mkdir(base, 0755);
	} else if (home) {
		char base[900];
		snprintf(base, sizeof(base), "%s/.config", home);
		mkdir(base, 0755);
	}
	mkdir(dir, 0755);

	FILE *f = fopen(path, "r");
	if (!f) {		/* first run: write default template */
		f = fopen(path, "wx");
		if (f) {
			fputs(default_config, f);
			fclose(f);
		}
		return;
	}
	fclose(f);

	sync_config_file(path);

	f = fopen(path, "r");
	if (!f) return;
	char line[1024];
	while (fgets(line, sizeof(line), f)) config_line(line);
	fclose(f);
}

enum grab { GRAB_NONE, GRAB_MOVE, GRAB_RESIZE };
enum hover_btn { BTN_NONE = -1, BTN_MIN = 0, BTN_MAX = 1, BTN_CLOSE = 2 };
enum snap_zone {
	SNAP_NONE = 0,
	SNAP_TOP_LEFT,
	SNAP_TOP_RIGHT,
	SNAP_BOTTOM_LEFT,
	SNAP_BOTTOM_RIGHT,
	SNAP_FULLSCREEN,
};

struct app {
	char id[256], name[128], exec[512];
	bool terminal, hidden;
};

struct launcher {
	struct wlr_scene_buffer *node;
	struct app apps[MAX_APPS];
	int napps;
	int match[MAX_APPS];	/* indices of matching apps */
	int nmatch, sel, top;
	char query[128];
};

struct server {
	struct wl_display *display;
	struct wlr_backend *backend;
	struct wlr_session *session;	/* NULL when running nested */
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_output_layout *layout;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wlr_seat *seat;

	/* scene layers from bottom to top */
	struct wlr_scene_rect *desktop;
	struct wlr_scene_buffer *wallpaper;
	cairo_surface_t *wallpaper_img;
	struct wlr_scene_tree *windows;
	struct wlr_scene_buffer *snap_preview;
	struct wlr_scene_buffer *pill, *stats_pill, *switcher, *help, *vol_pill;
	int switch_sel;
	struct launcher launcher;
	bool super_tap;
	bool super_left, super_right;	/* physical Super key state (evdev) */
	struct wl_event_source *clock;

	/* snap & animation state */
	enum snap_zone snap_zone;
	struct wlr_box snap_box;
	struct wl_event_source *anim_timer;

	/* volume & screenshot OSD state */
	int volume_pct;
	bool volume_muted;
	char osd_label[32];
	bool osd_custom;
	struct wl_event_source *vol_timer;

	/* config auto-reload via inotify */
	int inotify_fd, inotify_wd;
	struct wl_event_source *inotify_src;
	bool reloading_cfg;

	/* titlebar button hover state */
	struct toplevel *hover_win;
	int hover_btn;

	/* previous CPU counters for delta calculation */
	uint64_t prev_cpu_total, prev_cpu_idle;

	struct wl_list toplevels;	/* stack: first = topmost */
	struct toplevel *focused;
	struct wlr_box screen;
	int cascade;

	enum grab grab;
	struct toplevel *grabbed, *last_click;
	uint32_t last_click_time, edges, swallow;
	double grab_x, grab_y;
	struct wlr_box grab_box;

	struct wl_listener new_output, layout_change, new_input;
	struct wl_listener new_toplevel, new_popup, new_decoration;
	struct wl_listener motion, motion_abs, button, axis, frame;
	struct wl_listener request_cursor, request_selection, focus_change;
};

struct toplevel {
	struct wl_list link;
	struct server *server;
	struct wlr_xdg_toplevel *xdg;
	struct wlr_scene_tree *tree, *surface_tree;
	struct wlr_scene_buffer *frame;	/* rounded frame with titlebar */
	int x, y, cw, ch;		/* frame origin and content size */
	struct wlr_box saved;		/* saved frame origin + content size */
	bool ssd, maximized, fullscreen, minimized, snapped;

	/* smooth animation state */
	bool anim_active;
	int anim_elapsed;
	int anim_sx, anim_sy, anim_sw, anim_sh;
	int anim_tx, anim_ty, anim_tw, anim_th;

	struct wl_listener map, unmap, commit, destroy, set_title;
	struct wl_listener request_move, request_resize, request_maximize;
	struct wl_listener request_minimize, request_fullscreen;
};

struct output {
	struct server *server;
	struct wlr_output *wlr;
	struct wl_listener frame, request_state, destroy;
};

struct keyboard {
	struct server *server;
	struct wlr_keyboard *wlr;
	struct wl_listener modifiers, key, destroy;
};

struct popup {
	struct wlr_xdg_popup *xdg;
	struct wl_listener commit, destroy;
};

struct decoration {
	struct wlr_xdg_toplevel_decoration_v1 *wlr;
	struct wl_listener request_mode, commit, destroy;
};

static void clock_draw(struct server *s);

static void hook(struct wl_signal *signal, struct wl_listener *l, wl_notify_func_t fn) {
	l->notify = fn;
	wl_signal_add(signal, l);
}

static void spawn(const char *cmd) {
	if (fork() == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
}

static int run_sync(const char *cmd) {
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		setsid();
		signal(SIGCHLD, SIG_DFL);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) return -1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void spawn_terminal(void) {
	const char *term = getenv("TERMINAL");
	spawn(term && *term ? term : TERMINAL);
}

/* --- CPU & RAM metrics from /proc --- */

static int get_cpu_usage(struct server *s) {
	FILE *f = fopen("/proc/stat", "r");
	if (!f) return 0;
	uint64_t user, nice, sys, idle, iowait = 0, irq = 0, softirq = 0, steal = 0;
	int n = fscanf(f, "cpu %lu %lu %lu %lu %lu %lu %lu %lu",
				   &user, &nice, &sys, &idle, &iowait, &irq, &softirq, &steal);
	fclose(f);
	if (n < 4) return 0;

	uint64_t idle_all = idle + iowait;
	uint64_t total = user + nice + sys + idle_all + irq + softirq + steal;
	uint64_t d_total = total - s->prev_cpu_total;
	uint64_t d_idle = idle_all - s->prev_cpu_idle;
	s->prev_cpu_total = total;
	s->prev_cpu_idle = idle_all;

	if (d_total == 0) return 0;
	int pct = (int)((100 * (d_total - d_idle)) / d_total);
	return pct < 0 ? 0 : (pct > 100 ? 100 : pct);
}

static int get_ram_usage(void) {
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f) return 0;
	char line[256];
	uint64_t total = 0, avail = 0;
	while (fgets(line, sizeof(line), f)) {
		if (!strncmp(line, "MemTotal:", 9)) {
			sscanf(line + 9, "%lu", &total);
		} else if (!strncmp(line, "MemAvailable:", 13)) {
			sscanf(line + 13, "%lu", &avail);
		}
		if (total && avail) break;
	}
	fclose(f);
	if (total == 0) return 0;
	int pct = (int)((100 * (total - avail)) / total);
	return pct < 0 ? 0 : (pct > 100 ? 100 : pct);
}

/* --- application list from .desktop files --- */

/* strips field codes like %f, %U, etc. from Exec= */
static void clean_exec(char *dst, size_t n, const char *src) {
	size_t o = 0;
	for (; *src && o + 1 < n; src++) {
		if (*src == '%' && src[1]) {
			if (*++src == '%') dst[o++] = '%';
			continue;
		}
		dst[o++] = *src;
	}
	dst[o] = '\0';
}

static bool parse_desktop(const char *path, struct app *a) {
	FILE *f = fopen(path, "r");
	if (!f) return false;
	char line[1024];
	bool in_entry = false, is_app = false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '[') {
			in_entry = strcmp(line, "[Desktop Entry]") == 0;
			continue;
		}
		if (!in_entry) continue;
		if (!strncmp(line, "Name=", 5)) {
			snprintf(a->name, sizeof(a->name), "%s", line + 5);
		} else if (!strncmp(line, "Exec=", 5)) {
			clean_exec(a->exec, sizeof(a->exec), line + 5);
		} else if (!strcmp(line, "Type=Application")) {
			is_app = true;
		} else if (!strcmp(line, "Terminal=true")) {
			a->terminal = true;
		} else if (!strcmp(line, "NoDisplay=true") || !strcmp(line, "Hidden=true")) {
			a->hidden = true;
		}
	}
	fclose(f);
	return is_app && a->name[0] && a->exec[0];
}

static void scan_dir(struct launcher *l, const char *base) {
	char dir[1024], path[1400];
	snprintf(dir, sizeof(dir), "%s/applications", base);
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d)) && l->napps < MAX_APPS - 1) {
		const char *ext = strrchr(e->d_name, '.');
		if (!ext || strcmp(ext, ".desktop")) continue;
		/* earlier directory (e.g. ~/.local) shadows later ones */
		bool seen = false;
		for (int i = 0; i < l->napps && !seen; i++) {
			seen = !strcmp(l->apps[i].id, e->d_name);
		}
		if (seen) continue;
		struct app *a = &l->apps[l->napps];
		memset(a, 0, sizeof(*a));
		snprintf(a->id, sizeof(a->id), "%s", e->d_name);
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (parse_desktop(path, a)) l->napps++;
	}
	closedir(d);
}

static int by_name(const void *a, const void *b) {
	return strcasecmp(((const struct app *)a)->name, ((const struct app *)b)->name);
}

static void load_apps(struct launcher *l) {
	l->napps = 0;
	const char *home = getenv("HOME"), *dh = getenv("XDG_DATA_HOME");
	char buf[4096];
	if (dh) {
		scan_dir(l, dh);
	} else if (home) {
		snprintf(buf, sizeof(buf), "%s/.local/share", home);
		scan_dir(l, buf);
	}
	const char *dirs = getenv("XDG_DATA_DIRS");
	snprintf(buf, sizeof(buf), "%s:/var/lib/flatpak/exports/share",
			 dirs && *dirs ? dirs : "/usr/local/share:/usr/share");
	for (char *p = strtok(buf, ":"); p; p = strtok(NULL, ":")) {
		scan_dir(l, p);
	}
	qsort(l->apps, l->napps, sizeof(l->apps[0]), by_name);
	/* entry with empty exec triggers compositor exit */
	l->apps[l->napps++] = (struct app){ .name = "Log out" };
}

/* prefix matches first, followed by substring matches */
static void filter_apps(struct launcher *l) {
	size_t len = strlen(l->query);
	l->nmatch = l->sel = l->top = 0;
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < l->napps; i++) {
			const char *name = l->apps[i].name;
			if (l->apps[i].hidden) continue;
			bool prefix = !strncasecmp(name, l->query, len);
			if (pass == 0 ? prefix : !prefix && strcasestr(name, l->query)) {
				l->match[l->nmatch++] = i;
			}
		}
	}
}

/* --- rendering (cairo -> wlr_buffer) --- */

struct canvas {
	struct wlr_buffer base;
	cairo_surface_t *surface;
};

static void canvas_destroy(struct wlr_buffer *buf) {
	struct canvas *c = wl_container_of(buf, c, base);
	wlr_buffer_finish(buf);
	cairo_surface_destroy(c->surface);
	free(c);
}

static bool canvas_begin(struct wlr_buffer *buf, uint32_t flags, void **data,
						 uint32_t *format, size_t *stride) {
	struct canvas *c = wl_container_of(buf, c, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) return false;
	*data = cairo_image_surface_get_data(c->surface);
	*format = DRM_FORMAT_ARGB8888;
	*stride = cairo_image_surface_get_stride(c->surface);
	return true;
						 }

						 static void canvas_end(struct wlr_buffer *buf) {}

						 static const struct wlr_buffer_impl canvas_impl = {
							 .destroy = canvas_destroy,
							 .begin_data_ptr_access = canvas_begin,
							 .end_data_ptr_access = canvas_end,
						 };

						 static void rounded_path(cairo_t *cr, double x, double y, double w, double h, double r) {
							 const double q = 1.5707963267948966;	/* 90 degrees */
							 if (r < 0) r = 0;
							 if (r > w / 2) r = w / 2;
							 if (r > h / 2) r = h / 2;
							 cairo_new_sub_path(cr);
							 cairo_arc(cr, x + w - r, y + r, r, -q, 0);
							 cairo_arc(cr, x + w - r, y + h - r, r, 0, q);
							 cairo_arc(cr, x + r, y + h - r, r, q, 2 * q);
							 cairo_arc(cr, x + r, y + r, r, 2 * q, 3 * q);
							 cairo_close_path(cr);
						 }

						 static void rounded(cairo_t *cr, double x, double y, double w, double h,
											 double r, const float col[4]) {
							 rounded_path(cr, x, y, w, h, r);
							 cairo_set_source_rgba(cr, col[0], col[1], col[2], col[3]);
							 cairo_fill(cr);
											 }

											 static void rounded_outline(cairo_t *cr, double x, double y, double w, double h,
																		 double r, const float bg[4], const float border[4]) {
												 rounded_path(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, r);
												 cairo_set_source_rgba(cr, bg[0], bg[1], bg[2], bg[3]);
												 cairo_fill_preserve(cr);
												 cairo_set_line_width(cr, 1.0);
												 cairo_set_source_rgba(cr, border[0], border[1], border[2], border[3]);
												 cairo_stroke(cr);
																		 }

																		 /* clears buffer to transparent so alpha blending works properly */
																		 static cairo_t *canvas_new(struct canvas **out, int w, int h, const float bg[4],
																									int radius, int font_size) {
																			 if (w < 1) w = 1;
																			 if (h < 1) h = 1;
																			 struct canvas *c = calloc(1, sizeof(*c));
																			 wlr_buffer_init(&c->base, &canvas_impl, w, h);
																			 c->surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
																			 cairo_t *cr = cairo_create(c->surface);
																			 cairo_save(cr);
																			 cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
																			 cairo_paint(cr);
																			 cairo_restore(cr);

																			 if (bg) {
																				 if (radius > 0) {
																					 rounded(cr, 0, 0, w, h, radius, bg);
																				 } else {
																					 cairo_set_source_rgba(cr, bg[0], bg[1], bg[2], bg[3]);
																					 cairo_paint(cr);
																				 }
																			 }
																			 cairo_select_font_face(cr, cfg_font,
																									CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
																			 cairo_set_font_size(cr, font_size);
																			 *out = c;
																			 return cr;
																									}

																									static void canvas_show(struct wlr_scene_buffer *node, struct canvas *c, cairo_t *cr) {
																										cairo_destroy(cr);
																										cairo_surface_flush(c->surface);
																										wlr_scene_buffer_set_buffer(node, &c->base);
																										wlr_buffer_drop(&c->base);
																									}

																									/* vertically centered text clipped to width w */
																									static void text_col(cairo_t *cr, const char *str, int x, int y, int w, int h, const float col[4]) {
																										if (w <= 0) return;
																										cairo_save(cr);
																										cairo_rectangle(cr, x, y, w, h);
																										cairo_clip(cr);
																										cairo_set_source_rgba(cr, col[0], col[1], col[2], col[3]);
																										cairo_font_extents_t fe;
																										cairo_font_extents(cr, &fe);
																										double baseline = y + (h + fe.ascent - fe.descent) / 2.0;
																										cairo_move_to(cr, x, baseline);
																										cairo_show_text(cr, str ? str : "(untitled)");
																										cairo_restore(cr);
																									}

																									static void text(cairo_t *cr, const char *str, int x, int y, int w, int h) {
																										text_col(cr, str, x, y, w, h, col_text);
																									}

																									/* --- wallpaper --- */

																									static void wallpaper_load(struct server *s) {
																										if (s->wallpaper_img) {
																											cairo_surface_destroy(s->wallpaper_img);
																											s->wallpaper_img = NULL;
																										}
																										if (!cfg_wallpaper[0]) return;

																										char resolved[1024];
																										if (cfg_wallpaper[0] == '~' && getenv("HOME")) {
																											snprintf(resolved, sizeof(resolved), "%s%s", getenv("HOME"), cfg_wallpaper + 1);
																										} else {
																											snprintf(resolved, sizeof(resolved), "%s", cfg_wallpaper);
																										}

																										cairo_surface_t *img = cairo_image_surface_create_from_png(resolved);
																										if (cairo_surface_status(img) == CAIRO_STATUS_SUCCESS) {
																											s->wallpaper_img = img;
																										} else {
																											wlr_log(WLR_ERROR, "ARQ failed to load PNG wallpaper: %s", resolved);
																											cairo_surface_destroy(img);
																										}
																									}

																									static void wallpaper_draw(struct server *s, int x, int y, int w, int h) {
																										if (w <= 0 || h <= 0) return;
																										wlr_scene_node_set_position(&s->wallpaper->node, x, y);
																										if (!s->wallpaper_img || cfg_wallpaper_alpha <= 0.001f) {
																											wlr_scene_node_set_enabled(&s->wallpaper->node, false);
																											return;
																										}
																										wlr_scene_node_set_enabled(&s->wallpaper->node, true);

																										int iw = cairo_image_surface_get_width(s->wallpaper_img);
																										int ih = cairo_image_surface_get_height(s->wallpaper_img);
																										if (iw <= 0 || ih <= 0) return;

																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, w, h, NULL, 0, cfg_font_size);

																										/* aspect-fill (cover) scaling */
																										double sx = (double)w / iw;
																										double sy = (double)h / ih;
																										double scale = sx > sy ? sx : sy;
																										double dw = iw * scale;
																										double dh = ih * scale;
																										double dx = (w - dw) / 2.0;
																										double dy = (h - dh) / 2.0;

																										cairo_save(cr);
																										cairo_translate(cr, dx, dy);
																										cairo_scale(cr, scale, scale);
																										cairo_set_source_surface(cr, s->wallpaper_img, 0, 0);
																										cairo_paint_with_alpha(cr, cfg_wallpaper_alpha);
																										cairo_restore(cr);

																										canvas_show(s->wallpaper, c, cr);
																									}

																									static void apply_desktop_style(struct server *s, int x, int y, int w, int h) {
																										float dcol[4] = {
																											col_desktop[0], col_desktop[1], col_desktop[2],
																											col_desktop[3] * cfg_desktop_alpha
																										};
																										wlr_scene_node_set_position(&s->desktop->node, x, y);
																										wlr_scene_rect_set_size(s->desktop, w, h);
																										wlr_scene_rect_set_color(s->desktop, dcol);
																										wallpaper_draw(s, x, y, w, h);
																									}

																									/* --- window frames & titlebar button hover --- */

																									static void insets(struct toplevel *t, int *bw, int *th) {
																										int b = cfg_border;
																										/* content corners must fit inside the rounded outer frame */
																										int need = (cfg_radius * 3 + 9) / 10;
																										if (b < need) b = need;
																										*bw = t->ssd && !t->maximized && !t->fullscreen ? b : 0;
																										*th = t->ssd && !t->fullscreen ? cfg_title : 0;
																									}

																									static int hit_title_button(struct toplevel *t, double sx, double sy) {
																										int bw, th;
																										insets(t, &bw, &th);
																										if (!th) return BTN_NONE;
																										double x = sx - bw, y = sy - bw;
																										if (y < 0 || y >= th) return BTN_NONE;
																										double btns_start = t->cw - 3.0 * cfg_btn_w;
																										if (x < btns_start || x >= t->cw) return BTN_NONE;
																										int idx = (int)((x - btns_start) / cfg_btn_w);
																										if (idx < 0) idx = 0;
																										if (idx > 2) idx = 2;
																										return idx;
																									}

																									static void decorate(struct toplevel *t) {
																										int bw, th;
																										insets(t, &bw, &th);
																										const float *base_bg = t == t->server->focused ? col_focus : col_normal;
																										float bg[4] = { base_bg[0], base_bg[1], base_bg[2], base_bg[3] * cfg_title_alpha };
																										const float *tcol = t == t->server->focused ? col_text : col_text_dim;

																										wlr_scene_node_set_position(&t->tree->node, t->x, t->y);
																										wlr_scene_node_set_position(&t->surface_tree->node, bw, bw + th);
																										wlr_scene_node_set_enabled(&t->frame->node, th > 0 && t->cw > 0 && t->ch > 0);
																										if (!th || t->cw <= 0 || t->ch <= 0) return;

																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, t->cw + 2 * bw, t->ch + th + 2 * bw, bg,
																																 bw ? cfg_radius : 0, cfg_font_size);
																										text_col(cr, t->xdg->title, bw + 8, bw, t->cw - 3 * cfg_btn_w - 16, th, tcol);

																										int active_btn = (t->server->hover_win == t) ? t->server->hover_btn : BTN_NONE;
																										const char *btn[3] = { "–", "^", "×" };
																										for (int i = 0; i < 3; i++) {
																											bool hovered = (active_btn == i);
																											int bx = bw + t->cw - (3 - i) * cfg_btn_w;
																											if (hovered) {
																												int pad = 3;
																												int r = cfg_radius > 6 ? 6 : cfg_radius;
																												rounded(cr, bx + pad, bw + pad, cfg_btn_w - 2 * pad, th - 2 * pad, r, col_btn_hover_bg);
																											}
																											const float *bcol;
																											if (i == BTN_CLOSE) {
																												bcol = hovered ? col_btn_close_hover : col_btn_close;
																											} else {
																												bcol = hovered ? col_btn_other_hover : col_btn_other;
																											}
																											cairo_text_extents_t ext;
																											cairo_text_extents(cr, btn[i], &ext);
																											int off = (cfg_btn_w - (int)ext.x_advance) / 2;
																											if (off < 0) off = 0;
																											text_col(cr, btn[i], bx + off, bw, cfg_btn_w - off, th, bcol);
																										}
																										canvas_show(t->frame, c, cr);
																									}

																									/* --- smooth animations & snap tiles --- */

																									static double ease_out_cubic(double t) {
																										if (t <= 0.0) return 0.0;
																										if (t >= 1.0) return 1.0;
																										double inv = 1.0 - t;
																										return 1.0 - inv * inv * inv;
																									}

																									static bool any_anim_running(struct server *s) {
																										struct toplevel *t;
																										wl_list_for_each(t, &s->toplevels, link) {
																											if (t->anim_active && !t->minimized) return true;
																										}
																										return false;
																									}

																									static void schedule_anim_timer(struct server *s) {
																										if (s->anim_timer && any_anim_running(s)) {
																											wl_event_source_timer_update(s->anim_timer, ANIM_TICK_MS);
																										}
																									}

																									static void animate_toplevel(struct toplevel *t, int tx, int ty, int tw, int th) {
																										if (tw < 160) tw = 160;
																										if (th < 80) th = 80;
																										t->anim_sx = t->x;
																										t->anim_sy = t->y;
																										t->anim_sw = t->cw > 0 ? t->cw : tw;
																										t->anim_sh = t->ch > 0 ? t->ch : th;
																										t->anim_tx = tx;
																										t->anim_ty = ty;
																										t->anim_tw = tw;
																										t->anim_th = th;
																										t->anim_elapsed = 0;
																										t->anim_active = true;
																										wlr_xdg_toplevel_set_size(t->xdg, tw, th);
																										decorate(t);
																										schedule_anim_timer(t->server);
																									}

																									static int on_anim_tick(void *data) {
																										struct server *s = data;
																										bool still = false;
																										struct toplevel *t;
																										wl_list_for_each(t, &s->toplevels, link) {
																											if (!t->anim_active) continue;
																											t->anim_elapsed += ANIM_TICK_MS;
																											double raw = (double)t->anim_elapsed / (double)ANIM_DURATION_MS;
																											double p = ease_out_cubic(raw);

																											int nx = t->anim_sx + (int)((t->anim_tx - t->anim_sx) * p);
																											int ny = t->anim_sy + (int)((t->anim_ty - t->anim_sy) * p);
																											int nw = t->anim_sw + (int)((t->anim_tw - t->anim_sw) * p);
																											int nh = t->anim_sh + (int)((t->anim_th - t->anim_sh) * p);

																											if (raw >= 1.0) {
																												nx = t->anim_tx;
																												ny = t->anim_ty;
																												nw = t->anim_tw;
																												nh = t->anim_th;
																												t->anim_active = false;
																											} else {
																												still = true;
																											}

																											t->x = nx;
																											t->y = ny;
																											if (nw != t->cw || nh != t->ch) {
																												wlr_xdg_toplevel_set_size(t->xdg, nw, nh);
																											}
																											wlr_scene_node_set_position(&t->tree->node, t->x, t->y);
																											decorate(t);
																										}
																										if (still && s->anim_timer) {
																											wl_event_source_timer_update(s->anim_timer, ANIM_TICK_MS);
																										}
																										return 0;
																									}

																									static void snap_preview_hide(struct server *s) {
																										s->snap_zone = SNAP_NONE;
																										wlr_scene_node_set_enabled(&s->snap_preview->node, false);
																									}

																									static void snap_preview_show(struct server *s, enum snap_zone zone, struct wlr_box box) {
																										if (box.width < 120 || box.height < 80) return;
																										s->snap_zone = zone;
																										s->snap_box = box;

																										int pad = 6;
																										int px = box.x + pad;
																										int py = box.y + pad;
																										int pw = box.width - 2 * pad;
																										int ph = box.height - 2 * pad;
																										if (pw < 40) pw = box.width;
																										if (ph < 40) ph = box.height;

																										wlr_scene_node_set_position(&s->snap_preview->node, px, py);
																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, pw, ph, NULL, 0, cfg_font_size);

																										float fill[4] = { col_accent[0], col_accent[1], col_accent[2], 0.28f * cfg_panel_alpha };
																										float stroke[4] = { col_text[0], col_text[1], col_text[2], 0.65f * cfg_panel_alpha };
																										rounded_outline(cr, 0, 0, pw, ph, cfg_panel_radius, fill, stroke);

																										canvas_show(s->snap_preview, c, cr);
																										wlr_scene_node_raise_to_top(&s->snap_preview->node);
																										wlr_scene_node_set_enabled(&s->snap_preview->node, true);
																									}

																									static enum snap_zone detect_snap_zone(struct server *s, struct wlr_box *out_box) {
																										if (s->screen.width <= 0 || s->screen.height <= 0) return SNAP_NONE;
																										double mx = s->cursor->x;
																										double my = s->cursor->y;

																										int sx = s->screen.x;
																										int sy = s->screen.y + cfg_top_h;
																										int sw = s->screen.width;
																										int sh = s->screen.height - cfg_top_h;
																										if (sh < 120) sh = s->screen.height;

																										int half_w = sw / 2;
																										int half_h = sh / 2;
																										int rem_w = sw - half_w;
																										int rem_h = sh - half_h;

																										bool near_left = mx <= sx + SNAP_CORNER;
																										bool near_right = mx >= sx + sw - SNAP_CORNER;
																										bool near_top_edge = my <= s->screen.y + SNAP_EDGE;
																										bool near_top_corner = my <= sy + SNAP_CORNER;
																										bool near_bottom_corner = my >= sy + sh - SNAP_CORNER;

																										if (near_top_edge && !near_left && !near_right) {
																											*out_box = (struct wlr_box){ s->screen.x, s->screen.y, s->screen.width, s->screen.height };
																											return SNAP_FULLSCREEN;
																										}
																										if (near_left && near_top_corner) {
																											*out_box = (struct wlr_box){ sx, sy, half_w, half_h };
																											return SNAP_TOP_LEFT;
																										}
																										if (near_right && near_top_corner) {
																											*out_box = (struct wlr_box){ sx + half_w, sy, rem_w, half_h };
																											return SNAP_TOP_RIGHT;
																										}
																										if (near_left && near_bottom_corner) {
																											*out_box = (struct wlr_box){ sx, sy + half_h, half_w, rem_h };
																											return SNAP_BOTTOM_LEFT;
																										}
																										if (near_right && near_bottom_corner) {
																											*out_box = (struct wlr_box){ sx + half_w, sy + half_h, rem_w, rem_h };
																											return SNAP_BOTTOM_RIGHT;
																										}
																										return SNAP_NONE;
																									}

																									static void apply_snap(struct toplevel *t, enum snap_zone zone, struct wlr_box box) {
																										struct server *s = t->server;
																										if (!t->maximized && !t->fullscreen && !t->snapped) {
																											t->saved = (struct wlr_box){ t->x, t->y, t->cw, t->ch };
																										}

																										if (zone == SNAP_FULLSCREEN) {
																											t->snapped = false;
																											t->maximized = false;
																											t->fullscreen = true;
																											wlr_xdg_toplevel_set_maximized(t->xdg, false);
																											wlr_xdg_toplevel_set_fullscreen(t->xdg, true);
																											animate_toplevel(t, box.x, box.y, box.width, box.height);
																										} else {
																											int bw, th;
																											t->snapped = true;
																											t->maximized = false;
																											t->fullscreen = false;
																											wlr_xdg_toplevel_set_fullscreen(t->xdg, false);
																											wlr_xdg_toplevel_set_maximized(t->xdg, false);
																											insets(t, &bw, &th);
																											int cw = box.width - 2 * bw;
																											int ch = box.height - th - 2 * bw;
																											animate_toplevel(t, box.x, box.y, cw, ch);
																										}
																										clock_draw(s);
																									}

																									/* --- clock pill, system stats pill, volume/screenshot OSD pill, switcher, and help --- */

																									static void draw_pill(struct wlr_scene_buffer *node, int x, int y, int w, int h, const char *str) {
																										wlr_scene_node_set_position(&node->node, x, y);
																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, w, h, NULL, 0, cfg_pill_font_size);

																										float pbg[4] = { col_panel[0], col_panel[1], col_panel[2], col_panel[3] * cfg_pill_alpha };
																										float pbd[4] = {
																											col_panel_border[0], col_panel_border[1], col_panel_border[2],
																											col_panel_border[3] * cfg_pill_alpha
																										};
																										rounded_outline(cr, 0, 0, w, h, h / 2.0, pbg, pbd);

																										cairo_text_extents_t ext;
																										cairo_text_extents(cr, str, &ext);
																										int tx = (w - (int)ext.x_advance) / 2;
																										if (tx < 4) tx = 4;
																										text_col(cr, str, tx, 0, w - tx, h, col_pill_text);
																										canvas_show(node, c, cr);
																									}

																									static bool vol_open(struct server *s) {
																										return s->vol_pill->node.enabled;
																									}

																									static void vol_draw(struct server *s) {
																										if (s->screen.width <= 0) return;
																										int w = 236, h = 44;
																										int x = s->screen.x + (s->screen.width - w) / 2;
																										int y = s->screen.y + (s->screen.height - h) / 2;
																										wlr_scene_node_set_position(&s->vol_pill->node, x, y);

																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, w, h, NULL, 0, cfg_font_size);

																										float pbg[4] = { col_panel[0], col_panel[1], col_panel[2], col_panel[3] * cfg_panel_alpha };
																										float pbd[4] = {
																											col_panel_border[0], col_panel_border[1], col_panel_border[2],
																											col_panel_border[3] * cfg_panel_alpha
																										};
																										rounded_outline(cr, 0, 0, w, h, cfg_panel_radius, pbg, pbd);

																										if (s->osd_custom) {
																											cairo_text_extents_t ext;
																											cairo_text_extents(cr, s->osd_label, &ext);
																											int tx = (w - (int)ext.x_advance) / 2;
																											if (tx < 12) tx = 12;
																											text_col(cr, s->osd_label, tx, 0, w - 2 * tx, h, col_text);
																										} else {
																											float track_bg[4] = {
																												col_search_bg[0], col_search_bg[1], col_search_bg[2],
																												col_search_bg[3] * cfg_panel_alpha
																											};
																											float bar_fill[4] = {
																												col_accent[0], col_accent[1], col_accent[2],
																												col_accent[3] * cfg_panel_alpha
																											};
																											float txt_col[4] = {
																												s->volume_muted ? col_text_dim[0] : col_text[0],
																												s->volume_muted ? col_text_dim[1] : col_text[1],
																												s->volume_muted ? col_text_dim[2] : col_text[2],
																												(s->volume_muted ? col_text_dim[3] : col_text[3]) * cfg_panel_alpha
																											};

																											char label[32];
																											if (s->volume_muted) {
																												snprintf(label, sizeof(label), "MUTE");
																											} else {
																												snprintf(label, sizeof(label), "%d%%", s->volume_pct);
																											}
																											int label_w = 54;
																											text_col(cr, label, 16, 0, label_w, h, txt_col);

																											int bar_x = 16 + label_w + 6;
																											int bar_h = 8;
																											int bar_y = (h - bar_h) / 2;
																											int bar_w = w - bar_x - 16;
																											if (bar_w > 12) {
																												rounded(cr, bar_x, bar_y, bar_w, bar_h, bar_h / 2.0, track_bg);
																												int clamped = s->volume_pct < 0 ? 0 : (s->volume_pct > 100 ? 100 : s->volume_pct);
																												int fill_w = s->volume_muted ? 0 : (bar_w * clamped) / 100;
																												if (fill_w > 0) {
																													rounded(cr, bar_x, bar_y, fill_w, bar_h, bar_h / 2.0, bar_fill);
																												}
																											}
																										}

																										canvas_show(s->vol_pill, c, cr);
																										wlr_scene_node_raise_to_top(&s->vol_pill->node);
																										wlr_scene_node_set_enabled(&s->vol_pill->node, true);
																									}

																									static void show_osd_message(struct server *s, const char *msg) {
																										snprintf(s->osd_label, sizeof(s->osd_label), "%s", msg);
																										s->osd_custom = true;
																										vol_draw(s);
																										if (s->vol_timer) {
																											wl_event_source_timer_update(s->vol_timer, 1500);
																										}
																									}

																									static int on_vol_hide(void *data) {
																										struct server *s = data;
																										s->osd_custom = false;
																										wlr_scene_node_set_enabled(&s->vol_pill->node, false);
																										return 0;
																									}

																									/* --- screenshots (PNG in ~/Pictures) --- */

																									static void draw_wlr_buffer_to_cairo(cairo_t *cr, struct wlr_buffer *buf, int dx, int dy, int dw, int dh) {
																										if (!buf || buf->width <= 0 || buf->height <= 0 || dw <= 0 || dh <= 0) return;
																										void *data = NULL;
																										uint32_t fmt = 0;
																										size_t stride = 0;
																										if (!wlr_buffer_begin_data_ptr_access(buf, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &fmt, &stride)) {
																											return;
																										}
																										cairo_format_t cfmt = CAIRO_FORMAT_INVALID;
																										if (fmt == DRM_FORMAT_ARGB8888 || fmt == DRM_FORMAT_XRGB8888) {
																											cfmt = (fmt == DRM_FORMAT_ARGB8888) ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24;
																										}
																										if (cfmt != CAIRO_FORMAT_INVALID && data) {
																											cairo_surface_t *src = cairo_image_surface_create_for_data(
																												(unsigned char *)data, cfmt, buf->width, buf->height, (int)stride);
																											if (cairo_surface_status(src) == CAIRO_STATUS_SUCCESS) {
																												cairo_save(cr);
																												cairo_translate(cr, dx, dy);
																												if (buf->width != dw || buf->height != dh) {
																													cairo_scale(cr, (double)dw / buf->width, (double)dh / buf->height);
																												}
																												cairo_set_source_surface(cr, src, 0, 0);
																												cairo_paint(cr);
																												cairo_restore(cr);
																												cairo_surface_destroy(src);
																											}
																										}
																										wlr_buffer_end_data_ptr_access(buf);
																									}

																									static void draw_scene_buffer_overlay(cairo_t *cr, struct wlr_scene_buffer *sb, int ox, int oy) {
																										if (!sb || !sb->node.enabled) return;
																										int bx = sb->node.x - ox;
																										int by = sb->node.y - oy;
																										if (sb->buffer && sb->buffer->width > 0 && sb->buffer->height > 0) {
																											draw_wlr_buffer_to_cairo(cr, sb->buffer, bx, by, sb->buffer->width, sb->buffer->height);
																										}
																									}

																									static void take_screenshot(struct server *s) {
																										const char *home = getenv("HOME");
																										if (!home || !*home) return;
																										if (s->screen.width <= 0 || s->screen.height <= 0) return;

																										char pics_dir[1024];
																										snprintf(pics_dir, sizeof(pics_dir), "%s/Pictures", home);
																										mkdir(pics_dir, 0755);

																										char stamp[64] = "shot";
																										time_t tt = time(NULL);
																										struct tm *tm_info = localtime(&tt);
																										if (tm_info) {
																											strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", tm_info);
																										}

																										char out_path[1200];
																										snprintf(out_path, sizeof(out_path), "%s/arqwm-%s.png", pics_dir, stamp);

																										int w = s->screen.width;
																										int h = s->screen.height;
																										int ox = s->screen.x;
																										int oy = s->screen.y;

																										cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
																										if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return;
																										cairo_t *cr = cairo_create(surf);

																										/* 1. Desktop background & wallpaper */
																										float dcol[4] = {
																											col_desktop[0], col_desktop[1], col_desktop[2],
																											col_desktop[3] * cfg_desktop_alpha
																										};
																										cairo_set_source_rgba(cr, dcol[0], dcol[1], dcol[2], dcol[3]);
																										cairo_paint(cr);

																										if (s->wallpaper_img && cfg_wallpaper_alpha > 0.001f) {
																											int iw = cairo_image_surface_get_width(s->wallpaper_img);
																											int ih = cairo_image_surface_get_height(s->wallpaper_img);
																											if (iw > 0 && ih > 0) {
																												double sx = (double)w / iw;
																												double sy = (double)h / ih;
																												double scale = sx > sy ? sx : sy;
																												double dw = iw * scale;
																												double dh = ih * scale;
																												cairo_save(cr);
																												cairo_translate(cr, (w - dw) / 2.0, (h - dh) / 2.0);
																												cairo_scale(cr, scale, scale);
																												cairo_set_source_surface(cr, s->wallpaper_img, 0, 0);
																												cairo_paint_with_alpha(cr, cfg_wallpaper_alpha);
																												cairo_restore(cr);
																											}
																										}

																										/* 2. Windows from bottom (oldest) to top (focused) */
																										struct toplevel *t;
																										wl_list_for_each_reverse(t, &s->toplevels, link) {
																											if (t->minimized || !t->tree->node.enabled) continue;
																											int wx = t->x - ox;
																											int wy = t->y - oy;
																											int bw, th;
																											insets(t, &bw, &th);
																											const float *base_bg = t == s->focused ? col_focus : col_normal;
																											float bg[4] = { base_bg[0], base_bg[1], base_bg[2], base_bg[3] * cfg_title_alpha };
																											int fw = t->cw + 2 * bw;
																											int fh = t->ch + th + 2 * bw;
																											if (fw > 0 && fh > 0) {
																												rounded(cr, wx, wy, fw, fh, bw ? cfg_radius : 0, bg);
																												float body[4] = {
																													col_search_bg[0], col_search_bg[1], col_search_bg[2], 0.85f
																												};
																												rounded(cr, wx + bw, wy + bw + th, t->cw, t->ch, 4, body);
																												if (th > 0) {
																													text_col(cr, t->xdg->title, wx + bw + 8, wy + bw,
																															 t->cw - 3 * cfg_btn_w - 16, th, col_text);
																												}
																												if (t->xdg->base && t->xdg->base->surface && t->xdg->base->surface->buffer) {
																													struct wlr_client_buffer *cbuf = wlr_client_buffer_get(&t->xdg->base->surface->buffer->base);
																													if (cbuf && cbuf->source) {
																														draw_wlr_buffer_to_cairo(cr, cbuf->source, wx + bw, wy + bw + th, t->cw, t->ch);
																													}
																												}
																											}
																										}

																										/* 3. Top status pills (clock + CPU/RAM stats) */
																										if (!s->focused || !s->focused->fullscreen) {
																											int pill_y = (cfg_top_h - cfg_pill_h) / 2;
																											int clock_x = w - cfg_pill_w - cfg_pill_margin;
																											char now[64];
																											if (!tm_info || !strftime(now, sizeof(now), cfg_clock_fmt, tm_info)) {
																												snprintf(now, sizeof(now), "--:--");
																											}
																											float pbg[4] = { col_panel[0], col_panel[1], col_panel[2], col_panel[3] * cfg_pill_alpha };
																											float pbd[4] = {
																												col_panel_border[0], col_panel_border[1], col_panel_border[2],
																												col_panel_border[3] * cfg_pill_alpha
																											};
																											rounded_outline(cr, clock_x, pill_y, cfg_pill_w, cfg_pill_h, cfg_pill_h / 2.0, pbg, pbd);
																											text_col(cr, now, clock_x + 12, pill_y, cfg_pill_w - 24, cfg_pill_h, col_pill_text);

																											if (cfg_show_stats) {
																												int stats_x = clock_x - cfg_pill_gap - cfg_stats_w;
																												int ram = get_ram_usage();
																												char stats[64];
																												snprintf(stats, sizeof(stats), "RAM %d%%", ram);
																												rounded_outline(cr, stats_x, pill_y, cfg_stats_w, cfg_pill_h, cfg_pill_h / 2.0, pbg, pbd);
																												text_col(cr, stats, stats_x + 12, pill_y, cfg_stats_w - 24, cfg_pill_h, col_pill_text);
																											}
																										}

																										/* 4. Active overlays (snap preview, switcher, help, launcher) */
																										draw_scene_buffer_overlay(cr, s->snap_preview, ox, oy);
																										draw_scene_buffer_overlay(cr, s->switcher, ox, oy);
																										draw_scene_buffer_overlay(cr, s->help, ox, oy);
																										draw_scene_buffer_overlay(cr, s->launcher.node, ox, oy);

																										cairo_status_t status = cairo_surface_write_to_png(surf, out_path);
																										cairo_destroy(cr);
																										cairo_surface_destroy(surf);

																										if (status == CAIRO_STATUS_SUCCESS) {
																											wlr_log(WLR_INFO, "ARQ saved screenshot to %s", out_path);
																											show_osd_message(s, "SCREENSHOT");
																										} else {
																											wlr_log(WLR_ERROR, "ARQ failed to write screenshot to %s", out_path);
																											show_osd_message(s, "SHOT ERROR");
																										}
																									}

																									static bool read_wpctl_volume(int *out_pct, bool *out_muted) {
																										FILE *fp = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r");
																										if (!fp) return false;
																										char buf[128];
																										bool ok = false;
																										if (fgets(buf, sizeof(buf), fp)) {
																											double val = 0.0;
																											if (sscanf(buf, "Volume: %lf", &val) == 1) {
																												int pct = (int)(val * 100.0 + 0.5);
																												*out_pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
																												*out_muted = strstr(buf, "[MUTED]") != NULL;
																												ok = true;
																											}
																										}
																										return pclose(fp) != -1 && ok;
																									}

																									static bool read_pactl_volume(int *out_pct, bool *out_muted) {
																										FILE *fp = popen("LC_ALL=C pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null", "r");
																										if (!fp) return false;
																										char buf[256];
																										int pct = -1;
																										while (fgets(buf, sizeof(buf), fp)) {
																											char *p = strchr(buf, '%');
																											while (p && p > buf) {
																												char *s = p - 1;
																												while (s > buf && s[-1] >= '0' && s[-1] <= '9') s--;
																												if (s < p) {
																													pct = atoi(s);
																													break;
																												}
																												p = strchr(p + 1, '%');
																											}
																											if (pct >= 0) break;
																										}
																										int rc = pclose(fp);
																										if (rc == -1 || pct < 0) return false;
																										*out_pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);

																										fp = popen("LC_ALL=C pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null", "r");
																										if (fp) {
																											if (fgets(buf, sizeof(buf), fp)) {
																												*out_muted = strcasestr(buf, "yes") != NULL;
																											}
																											pclose(fp);
																										}
																										return true;
																									}

																									static void sync_volume_state(struct server *s) {
																										int pct = s->volume_pct;
																										bool muted = s->volume_muted;
																										if (read_wpctl_volume(&pct, &muted) || read_pactl_volume(&pct, &muted)) {
																											s->volume_pct = pct;
																											s->volume_muted = muted;
																										}
																									}

																									static void adjust_volume(struct server *s, int delta_pct, bool toggle_mute) {
																										s->osd_custom = false;
																										if (toggle_mute) {
																											if (run_sync("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle >/dev/null 2>&1") != 0 &&
																												run_sync("pactl set-sink-mute @DEFAULT_AUDIO_SINK@ toggle >/dev/null 2>&1") != 0) {
																												run_sync("amixer -q set Master toggle >/dev/null 2>&1");
																												}
																												s->volume_muted = !s->volume_muted;
																										} else if (delta_pct > 0) {
																											char cmd[256];
																											snprintf(cmd, sizeof(cmd), "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %d%%+ >/dev/null 2>&1", delta_pct);
																											if (run_sync(cmd) != 0) {
																												snprintf(cmd, sizeof(cmd), "pactl set-sink-volume @DEFAULT_AUDIO_SINK@ +%d%% >/dev/null 2>&1", delta_pct);
																												if (run_sync(cmd) != 0) {
																													snprintf(cmd, sizeof(cmd), "amixer -q set Master %d%%+ >/dev/null 2>&1", delta_pct);
																													run_sync(cmd);
																												}
																											}
																											s->volume_muted = false;
																											s->volume_pct += delta_pct;
																											if (s->volume_pct > 100) s->volume_pct = 100;
																										} else {
																											int step = -delta_pct;
																											char cmd[256];
																											snprintf(cmd, sizeof(cmd), "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %d%%- >/dev/null 2>&1", step);
																											if (run_sync(cmd) != 0) {
																												snprintf(cmd, sizeof(cmd), "pactl set-sink-volume @DEFAULT_AUDIO_SINK@ -%d%% >/dev/null 2>&1", step);
																												if (run_sync(cmd) != 0) {
																													snprintf(cmd, sizeof(cmd), "amixer -q set Master %d%%- >/dev/null 2>&1", step);
																													run_sync(cmd);
																												}
																											}
																											s->volume_muted = false;
																											s->volume_pct -= step;
																											if (s->volume_pct < 0) s->volume_pct = 0;
																										}
																										sync_volume_state(s);
																										vol_draw(s);
																										if (s->vol_timer) {
																											wl_event_source_timer_update(s->vol_timer, 1500);
																										}
																									}

																									static void clock_draw(struct server *s) {
																										if (s->screen.width <= 0) return;
																										bool hidden = s->focused && s->focused->fullscreen;
																										wlr_scene_node_set_enabled(&s->pill->node, !hidden);
																										wlr_scene_node_set_enabled(&s->stats_pill->node, !hidden && cfg_show_stats);
																										if (hidden) return;

																										int pill_y = s->screen.y + (cfg_top_h - cfg_pill_h) / 2;
																										int clock_x = s->screen.x + s->screen.width - cfg_pill_w - cfg_pill_margin;

																										char now[64];
																										time_t tt = time(NULL);
																										struct tm *tm_info = localtime(&tt);
																										if (!tm_info || !strftime(now, sizeof(now), cfg_clock_fmt, tm_info)) {
																											snprintf(now, sizeof(now), "--:--");
																										}
																										draw_pill(s->pill, clock_x, pill_y, cfg_pill_w, cfg_pill_h, now);

																										if (cfg_show_stats) {
																											int stats_x = clock_x - cfg_pill_gap - cfg_stats_w;
																											int cpu = get_cpu_usage(s);
																											int ram = get_ram_usage();
																											char stats[64];
																											snprintf(stats, sizeof(stats), "CPU %d%%  RAM %d%%", cpu, ram);
																											draw_pill(s->stats_pill, stats_x, pill_y, cfg_stats_w, cfg_pill_h, stats);
																										}
																									}

																									static bool switcher_open(struct server *s) {
																										return s->switcher->node.enabled;
																									}

																									static void switcher_draw(struct server *s) {
																										int n = wl_list_length(&s->toplevels);
																										int rows = n < cfg_rows ? n : cfg_rows;
																										int first = s->switch_sel >= rows ? s->switch_sel - rows + 1 : 0;
																										int h = rows * cfg_row_h + 16;

																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, cfg_switch_w, h, NULL, 0, cfg_font_size);

																										float pbg[4] = { col_panel[0], col_panel[1], col_panel[2], col_panel[3] * cfg_panel_alpha };
																										float pbd[4] = {
																											col_panel_border[0], col_panel_border[1], col_panel_border[2],
																											col_panel_border[3] * cfg_panel_alpha
																										};
																										rounded_outline(cr, 0, 0, cfg_switch_w, h, cfg_panel_radius, pbg, pbd);

																										int i = 0;
																										struct toplevel *t;
																										wl_list_for_each(t, &s->toplevels, link) {
																											if (i >= first && i < first + rows) {
																												int y = 8 + (i - first) * cfg_row_h;
																												if (i == s->switch_sel) {
																													rounded(cr, 8, y, cfg_switch_w - 16, cfg_row_h, 8, col_accent);
																												}
																												char line[256];
																												snprintf(line, sizeof(line), "%s  —  %s",
																														 t->xdg->app_id ? t->xdg->app_id : "?",
									 t->xdg->title ? t->xdg->title : "");
																												text(cr, line, 20, y, cfg_switch_w - 40, cfg_row_h);
																											}
																											i++;
																										}
																										wlr_scene_node_set_position(&s->switcher->node,
																																	s->screen.x + (s->screen.width - cfg_switch_w) / 2,
																																	s->screen.y + (s->screen.height - h) / 2);
																										canvas_show(s->switcher, c, cr);
																										wlr_scene_node_set_enabled(&s->switcher->node, true);
																									}

																									static bool help_open(struct server *s) {
																										return s->help->node.enabled;
																									}

																									static void help_draw(struct server *s) {
																										int count = (int)(sizeof(help_bindings) / sizeof(help_bindings[0]));
																										int w = cfg_launch_w;
																										int row_h = cfg_row_h < 24 ? 24 : cfg_row_h;
																										int header_h = row_h + 12;
																										int h = header_h + count * row_h + 16;

																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, w, h, NULL, 0, cfg_font_size);

																										float pbg[4] = { col_panel[0], col_panel[1], col_panel[2], col_panel[3] * cfg_panel_alpha };
																										float pbd[4] = {
																											col_panel_border[0], col_panel_border[1], col_panel_border[2],
																											col_panel_border[3] * cfg_panel_alpha
																										};
																										rounded_outline(cr, 0, 0, w, h, cfg_panel_radius, pbg, pbd);

																										text_col(cr, "arqwm — Shortcuts (Super+H or Esc to close)",
																												 20, 8, w - 40, row_h, col_text);

																										int key_col_w = 190;
																										for (int i = 0; i < count; i++) {
																											int y = header_h + i * row_h;
																											if (i % 2 == 0) {
																												rounded(cr, 8, y, w - 16, row_h, 6, col_search_bg);
																											}
																											text_col(cr, help_bindings[i].key, 18, y, key_col_w - 12, row_h, col_text);
																											text_col(cr, help_bindings[i].desc, 18 + key_col_w, y, w - 28 - key_col_w, row_h, col_text_dim);
																										}

																										wlr_scene_node_set_position(&s->help->node,
																																	s->screen.x + (s->screen.width - w) / 2,
																																	s->screen.y + (s->screen.height - h) / 2);
																										canvas_show(s->help, c, cr);
																									}

																									static void help_toggle(struct server *s) {
																										if (help_open(s)) {
																											wlr_scene_node_set_enabled(&s->help->node, false);
																											return;
																										}
																										wlr_scene_node_set_enabled(&s->launcher.node->node, false);
																										wlr_scene_node_set_enabled(&s->switcher->node, false);
																										help_draw(s);
																										wlr_scene_node_raise_to_top(&s->help->node);
																										wlr_scene_node_set_enabled(&s->help->node, true);
																									}

																									/* --- launcher --- */

																									static void launcher_draw(struct server *s) {
																										struct launcher *l = &s->launcher;
																										int h = cfg_search_h + cfg_rows * cfg_row_h;
																										wlr_scene_node_set_position(&l->node->node,
																																	s->screen.x + (s->screen.width - cfg_launch_w) / 2,
																																	s->screen.y + (s->screen.height - h) / 3);

																										struct canvas *c;
																										cairo_t *cr = canvas_new(&c, cfg_launch_w, h + 8, NULL, 0, cfg_font_size);

																										float pbg[4] = { col_panel[0], col_panel[1], col_panel[2], col_panel[3] * cfg_panel_alpha };
																										float pbd[4] = {
																											col_panel_border[0], col_panel_border[1], col_panel_border[2],
																											col_panel_border[3] * cfg_panel_alpha
																										};
																										rounded_outline(cr, 0, 0, cfg_launch_w, h + 8, cfg_panel_radius, pbg, pbd);
																										rounded(cr, 8, 8, cfg_launch_w - 16, cfg_search_h - 14, 8, col_search_bg);

																										char line[160];
																										snprintf(line, sizeof(line), "%s|", l->query);
																										text_col(cr, l->query[0] ? line : "|  Type to find",
																												 20, 1, cfg_launch_w - 32, cfg_search_h,
								   l->query[0] ? col_text : col_text_dim);

																										for (int i = 0; i < cfg_rows && l->top + i < l->nmatch; i++) {
																											int y = cfg_search_h + i * cfg_row_h;
																											if (l->top + i == l->sel) {
																												rounded(cr, 8, y, cfg_launch_w - 16, cfg_row_h, 8, col_accent);
																											}
																											text(cr, l->apps[l->match[l->top + i]].name, 20, y, cfg_launch_w - 32, cfg_row_h);
																										}
																										canvas_show(l->node, c, cr);
																									}

																									static bool launcher_open(struct server *s) {
																										return s->launcher.node->node.enabled;
																									}

																									static void launcher_show(struct server *s) {
																										struct launcher *l = &s->launcher;
																										wlr_scene_node_set_enabled(&s->help->node, false);
																										load_apps(l);
																										l->query[0] = '\0';
																										filter_apps(l);
																										wlr_seat_keyboard_notify_clear_focus(s->seat);	/* route key events to launcher */
																										wlr_scene_node_set_enabled(&l->node->node, true);
																										launcher_draw(s);
																										wlr_log(WLR_INFO, "ARQ launcher opened x=%d y=%d", l->node->node.x, l->node->node.y);
																									}

																									static void focus(struct server *s, struct toplevel *t);

																									/* closes launcher and returns keyboard focus to active window */
																									static void launcher_hide(struct server *s) {
																										wlr_scene_node_set_enabled(&s->launcher.node->node, false);
																										focus(s, s->focused);
																									}

																									static void launcher_move(struct server *s, int d) {
																										struct launcher *l = &s->launcher;
																										if (!l->nmatch) return;
																										l->sel = (l->sel + d + l->nmatch) % l->nmatch;
																										if (l->sel < l->top) l->top = l->sel;
																										if (l->sel >= l->top + cfg_rows) l->top = l->sel - cfg_rows + 1;
																										launcher_draw(s);
																									}

																									static void launcher_run(struct server *s) {
																										struct launcher *l = &s->launcher;
																										if (!l->nmatch) return;
																										struct app *a = &l->apps[l->match[l->sel]];
																										launcher_hide(s);
																										if (!a->exec[0]) {
																											wl_display_terminate(s->display);
																										} else if (a->terminal) {
																											char cmd[600];
																											snprintf(cmd, sizeof(cmd), "${TERMINAL:-" TERMINAL "} -e %s", a->exec);
																											spawn(cmd);
																										} else {
																											spawn(a->exec);
																										}
																									}

																									static void launcher_type(struct server *s, const char *utf8) {
																										struct launcher *l = &s->launcher;
																										if (strlen(l->query) + strlen(utf8) >= sizeof(l->query)) return;
																										strcat(l->query, utf8);
																										filter_apps(l);
																										launcher_draw(s);
																									}

																									static void launcher_key(struct server *s, xkb_keysym_t sym, const char *utf8) {
																										struct launcher *l = &s->launcher;
																										switch (sym) {
																											case XKB_KEY_Escape:
																												launcher_hide(s);
																												return;
																											case XKB_KEY_Return:
																											case XKB_KEY_KP_Enter:
																												launcher_run(s);
																												return;
																											case XKB_KEY_Down:
																											case XKB_KEY_Tab:
																												launcher_move(s, 1);
																												return;
																											case XKB_KEY_Up:
																											case XKB_KEY_ISO_Left_Tab:
																												launcher_move(s, -1);
																												return;
																											case XKB_KEY_BackSpace: {
																												size_t n = strlen(l->query);
																												/* erase full UTF-8 codepoint rather than a single byte */
																												while (n && (l->query[--n] & 0xC0) == 0x80) {}
																												l->query[n] = '\0';
																												filter_apps(l);
																												launcher_draw(s);
																												return;
																											}
																										}
																										if (utf8) launcher_type(s, utf8);
																									}

																									static int on_clock(void *data) {
																										struct server *s = data;
																										clock_draw(s);
																										wl_event_source_timer_update(s->clock, 2000);
																										return 0;
																									}

																									/* --- focus & window states --- */

																									static void focus(struct server *s, struct toplevel *t) {
																										struct toplevel *prev = s->focused;
																										s->focused = t;
																										if (launcher_open(s)) wlr_log(WLR_INFO, "ARQ launcher closed by focus()");
																										wlr_scene_node_set_enabled(&s->launcher.node->node, false);
																										wlr_scene_node_set_enabled(&s->switcher->node, false);
																										wlr_scene_node_set_enabled(&s->help->node, false);
																										if (prev && prev != t) {
																											wlr_xdg_toplevel_set_activated(prev->xdg, false);
																											decorate(prev);
																										}
																										if (!t) {
																											wlr_seat_keyboard_notify_clear_focus(s->seat);
																											clock_draw(s);
																											return;
																										}
																										t->minimized = false;
																										wlr_scene_node_set_enabled(&t->tree->node, true);
																										wlr_scene_node_raise_to_top(&t->tree->node);
																										wl_list_remove(&t->link);
																										wl_list_insert(&s->toplevels, &t->link);
																										wlr_xdg_toplevel_set_activated(t->xdg, true);
																										struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
																										if (kb) {
																											wlr_seat_keyboard_notify_enter(s->seat, t->xdg->base->surface,
																																		   kb->keycodes, kb->num_keycodes, &kb->modifiers);
																										}
																										decorate(t);
																										clock_draw(s);
																									}

																									static void focus_next(struct server *s) {
																										struct toplevel *t;
																										wl_list_for_each(t, &s->toplevels, link) {
																											if (!t->minimized) {
																												focus(s, t);
																												return;
																											}
																										}
																										focus(s, NULL);
																									}

																									static void switcher_commit(struct server *s) {
																										wlr_scene_node_set_enabled(&s->switcher->node, false);
																										int i = 0;
																										struct toplevel *t;
																										wl_list_for_each(t, &s->toplevels, link) {
																											if (i++ == s->switch_sel) {
																												focus(s, t);
																												return;
																											}
																										}
																									}

																									static void minimize(struct toplevel *t) {
																										t->minimized = true;
																										t->anim_active = false;
																										wlr_scene_node_set_enabled(&t->tree->node, false);
																										/* push to bottom of stack so Alt+Tab reaches it last */
																										wl_list_remove(&t->link);
																										wl_list_insert(t->server->toplevels.prev, &t->link);
																										focus_next(t->server);
																									}

																									static void set_state(struct toplevel *t, bool maximized, bool fullscreen) {
																										struct server *s = t->server;
																										if (!t->maximized && !t->fullscreen && !t->snapped) {
																											t->saved = (struct wlr_box){ t->x, t->y, t->cw, t->ch };
																										}
																										t->maximized = maximized;
																										t->fullscreen = fullscreen;
																										if (maximized || fullscreen) t->snapped = false;
																										wlr_xdg_toplevel_set_maximized(t->xdg, maximized);
																										wlr_xdg_toplevel_set_fullscreen(t->xdg, fullscreen);

																										int bw, th, tx = t->saved.x, ty = t->saved.y, tw = t->saved.width, th_sz = t->saved.height;
																										insets(t, &bw, &th);
																										if (fullscreen || maximized) {
																											tx = s->screen.x;
																											ty = s->screen.y + (fullscreen ? 0 : cfg_top_h);
																											tw = s->screen.width;
																											th_sz = s->screen.height - (fullscreen ? 0 : cfg_top_h + th);
																										}
																										animate_toplevel(t, tx, ty, tw, th_sz);
																										clock_draw(s);
																									}

																									static void begin_grab(struct toplevel *t, enum grab grab, uint32_t edges) {
																										struct server *s = t->server;
																										if (t->fullscreen) return;
																										if (t->maximized && grab == GRAB_RESIZE) return;
																										t->anim_active = false;
																										s->grab = grab;
																										s->grabbed = t;
																										s->edges = edges;
																										s->grab_x = s->cursor->x;
																										s->grab_y = s->cursor->y;
																										s->grab_box = (struct wlr_box){ t->x, t->y, t->cw, t->ch };
																									}

																									static void end_grab(struct server *s) {
																										if (s->grab == GRAB_MOVE && s->grabbed && s->snap_zone != SNAP_NONE) {
																											apply_snap(s->grabbed, s->snap_zone, s->snap_box);
																										}
																										snap_preview_hide(s);
																										s->grab = GRAB_NONE;
																										s->grabbed = NULL;
																									}

																									static void process_grab(struct server *s) {
																										struct toplevel *t = s->grabbed;
																										int dx = s->cursor->x - s->grab_x, dy = s->cursor->y - s->grab_y;
																										struct wlr_box b = s->grab_box;

																										if (s->grab == GRAB_MOVE) {
																											if (t->maximized || t->snapped) {
																												/* un-snap / unmaximize only after pointer threshold so double-click works */
																												if (abs(dx) + abs(dy) < 6) return;
																												int restore_w = t->saved.width > 0 ? t->saved.width : 640;
																												int restore_h = t->saved.height > 0 ? t->saved.height : 400;
																												t->maximized = false;
																												t->snapped = false;
																												wlr_xdg_toplevel_set_maximized(t->xdg, false);
																												t->x = s->cursor->x - restore_w / 2;
																												t->y = s->screen.y + cfg_top_h;
																												wlr_xdg_toplevel_set_size(t->xdg, restore_w, restore_h);
																												wlr_scene_node_set_position(&t->tree->node, t->x, t->y);
																												decorate(t);
																												s->grab_x = s->cursor->x;
																												s->grab_y = s->cursor->y;
																												s->grab_box = (struct wlr_box){ t->x, t->y, restore_w, restore_h };
																												return;
																											}
																											t->x = b.x + dx;
																											int top = s->screen.y + cfg_top_h;
																											t->y = b.y + dy < top ? top : b.y + dy;
																											wlr_scene_node_set_position(&t->tree->node, t->x, t->y);

																											struct wlr_box zbox;
																											enum snap_zone z = detect_snap_zone(s, &zbox);
																											if (z != SNAP_NONE) {
																												snap_preview_show(s, z, zbox);
																											} else {
																												snap_preview_hide(s);
																											}
																											return;
																										}
																										int w = b.width, h = b.height;
																										if (s->edges & WLR_EDGE_LEFT) w -= dx;
																										if (s->edges & WLR_EDGE_RIGHT) w += dx;
																										if (s->edges & WLR_EDGE_TOP) h -= dy;
																										if (s->edges & WLR_EDGE_BOTTOM) h += dy;
																										wlr_xdg_toplevel_set_size(t->xdg, w < 160 ? 160 : w, h < 80 ? 80 : h);
																									}

																									/* --- keyboard & config auto-reload --- */

																									static void reload_config(struct server *s) {
																										if (s->reloading_cfg) return;
																										s->reloading_cfg = true;

																										load_config();
																										wallpaper_load(s);

																										struct wlr_box all;
																										wlr_output_layout_get_box(s->layout, NULL, &all);
																										apply_desktop_style(s, all.x, all.y, all.width, all.height);

																										struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
																										if (kb) {
																											wlr_keyboard_set_repeat_info(kb, cfg_repeat_rate, cfg_repeat_delay);
																										}
																										struct toplevel *t;
																										wl_list_for_each(t, &s->toplevels, link) {
																											if (t->maximized || t->fullscreen) set_state(t, t->maximized, t->fullscreen);
																											else decorate(t);
																										}
																										if (s->snap_zone != SNAP_NONE) snap_preview_show(s, s->snap_zone, s->snap_box);
																										if (launcher_open(s)) launcher_draw(s);
																										if (switcher_open(s)) switcher_draw(s);
																										if (help_open(s)) help_draw(s);
																										if (vol_open(s)) vol_draw(s);
																										clock_draw(s);

																										s->reloading_cfg = false;
																										wlr_log(WLR_INFO, "ARQ configuration reloaded");
																									}

																									static int on_inotify(int fd, uint32_t mask, void *data) {
																										(void)fd;
																										(void)mask;
																										struct server *s = data;
																										char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
																										bool changed = false;

																										for (;;) {
																											ssize_t len = read(s->inotify_fd, buf, sizeof(buf));
																											if (len <= 0) {
																												if (errno == EAGAIN || errno == EWOULDBLOCK) break;
																												break;
																											}
																											for (char *ptr = buf; ptr < buf + len; ) {
																												struct inotify_event *ev = (struct inotify_event *)ptr;
																												if (ev->len > 0 && !strcmp(ev->name, "config")) {
																													if (ev->mask & (IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE)) {
																														changed = true;
																													}
																												}
																												ptr += sizeof(struct inotify_event) + ev->len;
																											}
																										}
																										if (changed && !s->reloading_cfg) {
																											reload_config(s);
																										}
																										return 0;
																									}

																									static void setup_config_watch(struct server *s) {
																										s->inotify_fd = -1;
																										s->inotify_wd = -1;
																										s->inotify_src = NULL;

																										char dir[960], path[1024];
																										if (!get_config_dir_and_path(dir, sizeof(dir), path, sizeof(path))) return;

																										int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
																										if (fd < 0) return;
																										int wd = inotify_add_watch(fd, dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
																										if (wd < 0) {
																											close(fd);
																											return;
																										}
																										s->inotify_fd = fd;
																										s->inotify_wd = wd;
																										s->inotify_src = wl_event_loop_add_fd(wl_display_get_event_loop(s->display),
																																			  fd, WL_EVENT_READABLE, on_inotify, s);
																									}

																									/* physical Super key tracking independent of XKB layout */
																									static bool super_held(struct server *s, struct wlr_keyboard *kb) {
																										return s->super_left || s->super_right ||
																										(wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_LOGO) != 0;
																									}

																									static bool mod_held(struct server *s, struct wlr_keyboard *kb) {
																										return super_held(s, kb) ||
																										(wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_ALT) != 0;
																									}

																									static bool audio_key(struct server *s, xkb_keysym_t sym) {
																										switch (sym) {
																											case XKB_KEY_XF86AudioRaiseVolume:
																												adjust_volume(s, 5, false);
																												return true;
																											case XKB_KEY_XF86AudioLowerVolume:
																												adjust_volume(s, -5, false);
																												return true;
																											case XKB_KEY_XF86AudioMute:
																												adjust_volume(s, 0, true);
																												return true;
																										}
																										return false;
																									}

																									static bool keybinding(struct server *s, xkb_keysym_t sym, bool shift, bool super) {
																										struct toplevel *f = s->focused;
																										switch (sym) {
																											case XKB_KEY_Print:
																												take_screenshot(s);
																												return true;
																											case XKB_KEY_s:
																												if (!super) return false;
																												take_screenshot(s);
																											return true;
																											case XKB_KEY_t:
																												if (!super) return false;
																												spawn_terminal();
																											return true;
																											case XKB_KEY_h:
																												if (!super) return false;
																												help_toggle(s);
																											return true;
																											case XKB_KEY_d:		/* Super+D only: keep Alt+D available for apps */
																												if (!super) return false;
																												/* fall through */
																												case XKB_KEY_space:
																													if (launcher_open(s)) launcher_hide(s);
																													else launcher_show(s);
																													return true;
																												case XKB_KEY_Tab: {	/* switcher stays open while Alt/Super is held */
																													int n = wl_list_length(&s->toplevels);
																													if (!n) return true;
																													if (!switcher_open(s)) s->switch_sel = 0;
																													if (switcher_open(s) || f) {
																														s->switch_sel = (s->switch_sel + (shift ? n - 1 : 1)) % n;
																													}
																													switcher_draw(s);
																													return true;
																												}
																												case XKB_KEY_Escape:
																													if (help_open(s)) {
																														wlr_scene_node_set_enabled(&s->help->node, false);
																														return true;
																													}
																													if (!switcher_open(s)) return false;
																													wlr_scene_node_set_enabled(&s->switcher->node, false);
																											return true;
																												case XKB_KEY_F4:
																													if (f) wlr_xdg_toplevel_send_close(f->xdg);
																													return true;
																												case XKB_KEY_Return:
																													spawn_terminal();
																													return true;
																												case XKB_KEY_Up:
																													if (f) set_state(f, true, false);
																													return true;
																												case XKB_KEY_Down:
																													if (!f) return false;
																													if (f->maximized || f->fullscreen || f->snapped) set_state(f, false, false);
																													else minimize(f);
																													return true;
																												case XKB_KEY_r:
																													if (!shift) return false;
																													reload_config(s);
																											return true;
																												case XKB_KEY_e:
																													if (!shift) return false;
																													wl_display_terminate(s->display);
																											return true;
																										}
																										return false;
																									}

																									static void on_key(struct wl_listener *l, void *data) {
																										struct keyboard *k = wl_container_of(l, k, key);
																										struct server *s = k->server;
																										struct wlr_keyboard_key_event *ev = data;
																										uint32_t code = ev->keycode + 8;
																										bool handled = false;

																										const xkb_keysym_t *syms;
																										int n = xkb_state_key_get_syms(k->wlr->xkb_state, code, &syms);
																										xkb_keysym_t sym = n > 0 ? syms[0] : XKB_KEY_NoSymbol;
																										bool is_left = ev->keycode == KEY_LEFTMETA || sym == XKB_KEY_Super_L;
																										bool is_right = ev->keycode == KEY_RIGHTMETA || sym == XKB_KEY_Super_R;
																										bool is_super = is_left || is_right;
																										if (is_left)
																											s->super_left = ev->state == WL_KEYBOARD_KEY_STATE_PRESSED;
																										if (is_right)
																											s->super_right = ev->state == WL_KEYBOARD_KEY_STATE_PRESSED;

																										if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
																											s->super_tap = is_super;
																											for (int i = 0; i < n && !handled; i++) {
																												handled = audio_key(s, syms[i]);
																											}
																											for (int i = 0; i < n && !handled; i++) {
																												if (syms[i] == XKB_KEY_Print) {
																													take_screenshot(s);
																													handled = true;
																												}
																											}
																											for (int i = 0; i < n; i++) {	/* Ctrl+Alt+Fn: VT switching */
																												if (s->session && syms[i] >= XKB_KEY_XF86Switch_VT_1 &&
																													syms[i] <= XKB_KEY_XF86Switch_VT_12) {
																													wlr_session_change_vt(s->session, syms[i] - XKB_KEY_XF86Switch_VT_1 + 1);
																												handled = true;
																													}
																											}
																											uint32_t mods = wlr_keyboard_get_modifiers(k->wlr);
																											if (!handled && mod_held(s, k->wlr)) {
																												const xkb_keysym_t *base;
																												int nb = xkb_keymap_key_get_syms_by_level(k->wlr->keymap, code,
																																						  xkb_state_key_get_layout(k->wlr->xkb_state, code), 0, &base);
																												for (int i = 0; i < nb && !handled; i++) {
																													handled = keybinding(s, base[i], mods & WLR_MODIFIER_SHIFT,
																																		 super_held(s, k->wlr));
																												}
																											}
																											if (!handled) {
																												char utf8[16] = {0};
																												xkb_state_key_get_utf8(k->wlr->xkb_state, code, utf8, sizeof(utf8));
																												bool printable = (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7f &&
																												!(mods & WLR_MODIFIER_CTRL) && !mod_held(s, k->wlr);
																												if (launcher_open(s)) {
																													launcher_key(s, sym, printable ? utf8 : NULL);
																													handled = true;
																												} else if (!s->focused && printable && utf8[0] != ' ') {
																													/* empty desktop: start typing to open launcher */
																													launcher_show(s);
																													launcher_type(s, utf8);
																													handled = true;
																												}
																											}
																										} else if (switcher_open(s) && !mod_held(s, k->wlr)) {
																											switcher_commit(s);
																										} else if (is_super && s->super_tap) {	/* single Super tap toggles launcher */
																											s->super_tap = false;
																											if (launcher_open(s)) launcher_hide(s);
																											else launcher_show(s);
																										}

																										if (!handled) {
																											wlr_seat_set_keyboard(s->seat, k->wlr);
																											wlr_seat_keyboard_notify_key(s->seat, ev->time_msec, ev->keycode, ev->state);
																										}
																									}

																									static void on_modifiers(struct wl_listener *l, void *data) {
																										struct keyboard *k = wl_container_of(l, k, modifiers);
																										if (switcher_open(k->server) &&
																											!mod_held(k->server, k->wlr)) {
																											switcher_commit(k->server);
																											}
																											wlr_seat_set_keyboard(k->server->seat, k->wlr);
																										wlr_seat_keyboard_notify_modifiers(k->server->seat, &k->wlr->modifiers);
																									}

																									static void on_keyboard_destroy(struct wl_listener *l, void *data) {
																										struct keyboard *k = wl_container_of(l, k, destroy);
																										wl_list_remove(&k->modifiers.link);
																										wl_list_remove(&k->key.link);
																										wl_list_remove(&k->destroy.link);
																										free(k);
																									}

																									static void on_new_input(struct wl_listener *l, void *data) {
																										struct server *s = wl_container_of(l, s, new_input);
																										struct wlr_input_device *dev = data;

																										if (dev->type == WLR_INPUT_DEVICE_KEYBOARD) {
																											struct keyboard *k = calloc(1, sizeof(*k));
																											k->server = s;
																											k->wlr = wlr_keyboard_from_input_device(dev);

																											struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
																											struct xkb_keymap *map = xkb_keymap_new_from_names(ctx, NULL,
																																							   XKB_KEYMAP_COMPILE_NO_FLAGS);
																											wlr_keyboard_set_keymap(k->wlr, map);
																											xkb_keymap_unref(map);
																											xkb_context_unref(ctx);
																											wlr_keyboard_set_repeat_info(k->wlr, cfg_repeat_rate, cfg_repeat_delay);

																											hook(&k->wlr->events.modifiers, &k->modifiers, on_modifiers);
																											hook(&k->wlr->events.key, &k->key, on_key);
																											hook(&dev->events.destroy, &k->destroy, on_keyboard_destroy);
																											wlr_seat_set_keyboard(s->seat, k->wlr);
																											if (s->focused) focus(s, s->focused);
																										} else if (dev->type == WLR_INPUT_DEVICE_POINTER) {
																											wlr_cursor_attach_input_device(s->cursor, dev);
																										}
																										wlr_seat_set_capabilities(s->seat,
																																  WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
																									}

																									/* --- pointer --- */

																									/* Returns scene node under cursor; *win = owning toplevel (or NULL). */
																									static struct wlr_scene_node *node_at(struct server *s, struct toplevel **win,
																																		  struct wlr_surface **surface, double *sx, double *sy) {
																										*win = NULL;
																										*surface = NULL;
																										struct wlr_scene_node *node = wlr_scene_node_at(&s->scene->tree.node,
																																						s->cursor->x, s->cursor->y, sx, sy);
																										if (!node) return NULL;
																										if (node->type == WLR_SCENE_NODE_BUFFER) {
																											struct wlr_scene_surface *ss =
																											wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
																											if (ss) *surface = ss->surface;
																										}
																										struct wlr_scene_tree *tree = node->parent;
																										while (tree && !tree->node.data) tree = tree->node.parent;
																										if (tree) *win = tree->node.data;
																										return node;
																																		  }

																																		  static void update_button_hover(struct server *s, struct toplevel *t,
																																										  struct wlr_scene_node *node, double sx, double sy) {
																																			  struct toplevel *next_win = NULL;
																																			  int next_btn = BTN_NONE;
																																			  if (s->grab == GRAB_NONE && t && node == &t->frame->node) {
																																				  int b = hit_title_button(t, sx, sy);
																																				  if (b != BTN_NONE) {
																																					  next_win = t;
																																					  next_btn = b;
																																				  }
																																			  }
																																			  if (next_win == s->hover_win && next_btn == s->hover_btn) return;
																																			  struct toplevel *old_win = s->hover_win;
																																			  s->hover_win = next_win;
																																			  s->hover_btn = next_btn;
																																			  if (old_win && old_win != next_win) decorate(old_win);
																																			  if (next_win) decorate(next_win);
																																										  }

																																										  static void pointer_update(struct server *s, uint32_t time) {
																																											  if (s->grab != GRAB_NONE) {
																																												  update_button_hover(s, NULL, NULL, 0, 0);
																																												  process_grab(s);
																																												  return;
																																											  }
																																											  double sx, sy;
																																											  struct toplevel *t;
																																											  struct wlr_surface *surface;
																																											  struct wlr_scene_node *node = node_at(s, &t, &surface, &sx, &sy);
																																											  update_button_hover(s, t, node, sx, sy);
																																											  if (surface) {
																																												  wlr_seat_pointer_notify_enter(s->seat, surface, sx, sy);
																																												  wlr_seat_pointer_notify_motion(s->seat, time, sx, sy);
																																											  } else {
																																												  wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
																																												  wlr_seat_pointer_clear_focus(s->seat);
																																											  }
																																										  }

																																										  static void on_motion(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, motion);
																																											  struct wlr_pointer_motion_event *ev = data;
																																											  wlr_cursor_move(s->cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
																																											  pointer_update(s, ev->time_msec);
																																										  }

																																										  static void on_motion_abs(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, motion_abs);
																																											  struct wlr_pointer_motion_absolute_event *ev = data;
																																											  wlr_cursor_warp_absolute(s->cursor, &ev->pointer->base, ev->x, ev->y);
																																											  pointer_update(s, ev->time_msec);
																																										  }

																																										  /* true = click consumed by WM and not forwarded to client */
																																										  static bool click(struct server *s, struct wlr_pointer_button_event *ev) {
																																											  double sx, sy;
																																											  struct toplevel *t;
																																											  struct wlr_surface *surface;
																																											  struct wlr_scene_node *node = node_at(s, &t, &surface, &sx, &sy);

																																											  s->super_tap = false;
																																											  if (help_open(s)) {
																																												  if (node == &s->help->node) return true;
																																												  wlr_scene_node_set_enabled(&s->help->node, false);
																																											  }
																																											  if (launcher_open(s)) {
																																												  if (node == &s->launcher.node->node) {
																																													  struct launcher *l = &s->launcher;
																																													  int i = l->top + ((int)sy - cfg_search_h) / cfg_row_h;
																																													  if (sy >= cfg_search_h && i < l->nmatch && i < l->top + cfg_rows && ev->button == BTN_LEFT) {
																																														  l->sel = i;
																																														  launcher_run(s);
																																													  }
																																													  return true;
																																												  }
																																												  launcher_hide(s);
																																											  }
																																											  if (node && (node == &s->pill->node || node == &s->stats_pill->node || node == &s->vol_pill->node)) {
																																												  return true;
																																											  }
																																											  if (!t) return false;
																																											  focus(s, t);

																																											  struct wlr_keyboard *kb = wlr_seat_get_keyboard(s->seat);
																																											  if (kb && mod_held(s, kb)) {
																																												  if (ev->button == BTN_LEFT) begin_grab(t, GRAB_MOVE, 0);
																																												  if (ev->button == BTN_RIGHT) {
																																													  begin_grab(t, GRAB_RESIZE, WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM);
																																												  }
																																												  return true;
																																											  }
																																											  if (surface) return false;
																																											  if (ev->button != BTN_LEFT) return true;

																																											  if (node != &t->frame->node) return true;
																																											  int bw, th;
																																											  insets(t, &bw, &th);
																																											  int x = sx - bw, y = sy - bw;	/* relative to inner frame */

																																											  if (x >= 0 && x < t->cw && y >= 0 && y < th) {	/* titlebar */
																																												  if (x >= t->cw - cfg_btn_w) {
																																													  wlr_xdg_toplevel_send_close(t->xdg);
																																												  } else if (x >= t->cw - 2 * cfg_btn_w) {
																																													  set_state(t, !t->maximized, false);
																																												  } else if (x >= t->cw - 3 * cfg_btn_w) {
																																													  minimize(t);
																																												  } else if (s->last_click == t && ev->time_msec - s->last_click_time < 400) {
																																													  s->last_click = NULL;
																																													  set_state(t, !t->maximized, false);
																																												  } else {
																																													  s->last_click = t;
																																													  s->last_click_time = ev->time_msec;
																																													  begin_grab(t, GRAB_MOVE, 0);
																																												  }
																																											  } else if (bw) {	/* borders */
																																												  int w = t->cw + 2 * bw, h = t->ch + th + 2 * bw;
																																												  uint32_t edges = 0;
																																												  if (sx < cfg_corner) edges |= WLR_EDGE_LEFT;
																																												  if (sx > w - cfg_corner) edges |= WLR_EDGE_RIGHT;
																																												  if (sy < bw) edges |= WLR_EDGE_TOP;
																																												  if (sy > h - cfg_corner) edges |= WLR_EDGE_BOTTOM;
																																												  if (edges) begin_grab(t, GRAB_RESIZE, edges);
																																											  }
																																											  return true;
																																										  }

																																										  static void on_button(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, button);
																																											  struct wlr_pointer_button_event *ev = data;
																																											  if (ev->state == WL_POINTER_BUTTON_STATE_PRESSED) {
																																												  if (click(s, ev)) {
																																													  s->swallow = ev->button;	/* swallow matching release event too */
																																													  return;
																																												  }
																																											  } else {
																																												  end_grab(s);
																																												  if (s->swallow == ev->button) {
																																													  s->swallow = 0;
																																													  return;
																																												  }
																																											  }
																																											  wlr_seat_pointer_notify_button(s->seat, ev->time_msec, ev->button, ev->state);
																																										  }

																																										  static void on_axis(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, axis);
																																											  struct wlr_pointer_axis_event *ev = data;
																																											  if (launcher_open(s)) {
																																												  if (ev->delta != 0) launcher_move(s, ev->delta > 0 ? 1 : -1);
																																												  return;
																																											  }
																																											  wlr_seat_pointer_notify_axis(s->seat, ev->time_msec, ev->orientation,
																																																		   ev->delta, ev->delta_discrete, ev->source, ev->relative_direction);
																																										  }

																																										  static void on_pointer_frame(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, frame);
																																											  wlr_seat_pointer_notify_frame(s->seat);
																																										  }

																																										  static void on_request_cursor(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, request_cursor);
																																											  struct wlr_seat_pointer_request_set_cursor_event *ev = data;
																																											  if (s->seat->pointer_state.focused_client == ev->seat_client) {
																																												  wlr_cursor_set_surface(s->cursor, ev->surface, ev->hotspot_x, ev->hotspot_y);
																																											  }
																																										  }

																																										  static void on_focus_change(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, focus_change);
																																											  struct wlr_seat_pointer_focus_change_event *ev = data;
																																											  if (!ev->new_surface) wlr_cursor_set_xcursor(s->cursor, s->cursor_mgr, "default");
																																										  }

																																										  static void on_request_selection(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, request_selection);
																																											  struct wlr_seat_request_set_selection_event *ev = data;
																																											  wlr_seat_set_selection(s->seat, ev->source, ev->serial);
																																										  }

																																										  /* --- outputs --- */

																																										  static void on_output_frame(struct wl_listener *l, void *data) {
																																											  struct output *o = wl_container_of(l, o, frame);
																																											  struct wlr_scene_output *so = wlr_scene_get_scene_output(o->server->scene, o->wlr);
																																											  wlr_scene_output_commit(so, NULL);
																																											  struct timespec now;
																																											  clock_gettime(CLOCK_MONOTONIC, &now);
																																											  wlr_scene_output_send_frame_done(so, &now);
																																										  }

																																										  static void on_output_state(struct wl_listener *l, void *data) {
																																											  struct output *o = wl_container_of(l, o, request_state);
																																											  const struct wlr_output_event_request_state *ev = data;
																																											  wlr_output_commit_state(o->wlr, ev->state);
																																										  }

																																										  static void on_output_destroy(struct wl_listener *l, void *data) {
																																											  struct output *o = wl_container_of(l, o, destroy);
																																											  wl_list_remove(&o->frame.link);
																																											  wl_list_remove(&o->request_state.link);
																																											  wl_list_remove(&o->destroy.link);
																																											  free(o);
																																										  }

																																										  static void on_new_output(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, new_output);
																																											  struct wlr_output *wlr = data;
																																											  wlr_output_init_render(wlr, s->allocator, s->renderer);

																																											  struct wlr_output_state state;
																																											  wlr_output_state_init(&state);
																																											  wlr_output_state_set_enabled(&state, true);
																																											  struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr);
																																											  if (mode) wlr_output_state_set_mode(&state, mode);
																																											  wlr_output_commit_state(wlr, &state);
																																											  wlr_output_state_finish(&state);

																																											  struct output *o = calloc(1, sizeof(*o));
																																											  o->server = s;
																																											  o->wlr = wlr;
																																											  hook(&wlr->events.frame, &o->frame, on_output_frame);
																																											  hook(&wlr->events.request_state, &o->request_state, on_output_state);
																																											  hook(&wlr->events.destroy, &o->destroy, on_output_destroy);

																																											  struct wlr_output_layout_output *lo = wlr_output_layout_add_auto(s->layout, wlr);
																																											  wlr_scene_output_layout_add_output(s->scene_layout, lo,
																																																				 wlr_scene_output_create(s->scene, wlr));
																																										  }

																																										  static void on_layout_change(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, layout_change);
																																											  struct wlr_output *out = wlr_output_layout_get_center_output(s->layout);
																																											  if (!out) return;
																																											  wlr_output_layout_get_box(s->layout, out, &s->screen);
																																											  struct wlr_box all;
																																											  wlr_output_layout_get_box(s->layout, NULL, &all);
																																											  apply_desktop_style(s, all.x, all.y, all.width, all.height);
																																											  clock_draw(s);
																																											  if (help_open(s)) help_draw(s);
																																											  if (vol_open(s)) vol_draw(s);
																																											  struct toplevel *t;
																																											  wl_list_for_each(t, &s->toplevels, link) {
																																												  if (t->maximized || t->fullscreen) set_state(t, t->maximized, t->fullscreen);
																																											  }
																																										  }

																																										  /* --- windows --- */

																																										  static void on_map(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, map);
																																											  struct server *s = t->server;
																																											  struct wlr_box *geo = &t->xdg->base->geometry;
																																											  int bw, th;
																																											  insets(t, &bw, &th);

																																											  int maxw = s->screen.width - 2 * bw;
																																											  int maxh = s->screen.height - cfg_top_h - th - 2 * bw;
																																											  int target_w = geo->width < maxw ? geo->width : maxw;
																																											  int target_h = geo->height < maxh ? geo->height : maxh;
																																											  if (target_w < 160 && maxw >= 160) target_w = 160;
																																											  if (target_h < 80 && maxh >= 80) target_h = 80;

																																											  int off = cfg_cascade * (s->cascade++ % 8);
																																											  int target_x = s->screen.x + (maxw - target_w) / 4 + off;
																																											  int target_y = s->screen.y + cfg_top_h + (maxh - target_h) / 4 + off;

																																											  t->cw = target_w;
																																											  t->ch = target_h;
																																											  t->x = target_x + 24;
																																											  t->y = target_y + 24;
																																											  wlr_xdg_toplevel_set_size(t->xdg, target_w, target_h);

																																											  wl_list_insert(&s->toplevels, &t->link);
																																											  focus(s, t);
																																											  animate_toplevel(t, target_x, target_y, target_w, target_h);
																																											  if (t->xdg->requested.maximized || t->xdg->requested.fullscreen) {
																																												  set_state(t, t->xdg->requested.maximized, t->xdg->requested.fullscreen);
																																											  }
																																										  }

																																										  static void on_unmap(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, unmap);
																																											  struct server *s = t->server;
																																											  t->anim_active = false;
																																											  if (s->grabbed == t) {
																																												  snap_preview_hide(s);
																																												  s->grab = GRAB_NONE;
																																												  s->grabbed = NULL;
																																											  }
																																											  if (s->last_click == t) s->last_click = NULL;
																																											  if (s->hover_win == t) {
																																												  s->hover_win = NULL;
																																												  s->hover_btn = BTN_NONE;
																																											  }
																																											  wl_list_remove(&t->link);
																																											  wlr_scene_node_set_enabled(&s->switcher->node, false);
																																											  wlr_scene_node_set_enabled(&t->tree->node, false);
																																											  t->maximized = t->fullscreen = t->minimized = t->snapped = false;
																																											  if (s->focused == t) {
																																												  s->focused = NULL;
																																												  focus_next(s);
																																											  }
																																											  clock_draw(s);
																																										  }

																																										  static void on_commit(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, commit);
																																											  if (t->xdg->base->initial_commit) {
																																												  wlr_xdg_toplevel_set_size(t->xdg, 0, 0);
																																												  return;
																																											  }
																																											  struct wlr_box *geo = &t->xdg->base->geometry;
																																											  if (!t->xdg->base->surface->mapped ||
																																												  (geo->width == t->cw && geo->height == t->ch)) {
																																												  return;
																																												  }
																																												  /* keep opposite edge anchored when resizing from top or left */
																																												  if (t->server->grabbed == t && t->server->grab == GRAB_RESIZE) {
																																													  if (t->server->edges & WLR_EDGE_LEFT) t->x += t->cw - geo->width;
																																													  if (t->server->edges & WLR_EDGE_TOP) t->y += t->ch - geo->height;
																																												  }
																																												  t->cw = geo->width;
																																											  t->ch = geo->height;
																																											  decorate(t);
																																										  }

																																										  static void on_set_title(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, set_title);
																																											  if (!t->xdg->base->surface->mapped) return;
																																											  decorate(t);
																																											  clock_draw(t->server);
																																										  }

																																										  static void on_toplevel_destroy(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, destroy);
																																											  if (t->server->hover_win == t) {
																																												  t->server->hover_win = NULL;
																																												  t->server->hover_btn = BTN_NONE;
																																											  }
																																											  struct wl_listener *all[] = {
																																												  &t->map, &t->unmap, &t->commit, &t->destroy, &t->set_title,
																																												  &t->request_move, &t->request_resize, &t->request_maximize,
																																												  &t->request_minimize, &t->request_fullscreen,
																																											  };
																																											  for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
																																												  wl_list_remove(&all[i]->link);
																																											  }
																																											  wlr_scene_node_destroy(&t->tree->node);
																																											  free(t);
																																										  }

																																										  /* client-side requests (e.g. CSD apps like GTK) */
																																										  static void on_request_move(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, request_move);
																																											  if (t->xdg->base->surface->mapped) begin_grab(t, GRAB_MOVE, 0);
																																										  }

																																										  static void on_request_resize(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, request_resize);
																																											  struct wlr_xdg_toplevel_resize_event *ev = data;
																																											  if (t->xdg->base->surface->mapped) begin_grab(t, GRAB_RESIZE, ev->edges);
																																										  }

																																										  static void on_request_maximize(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, request_maximize);
																																											  if (t->xdg->base->surface->mapped) {
																																												  set_state(t, t->xdg->requested.maximized, t->fullscreen);
																																											  } else if (t->xdg->base->initialized) {
																																												  wlr_xdg_surface_schedule_configure(t->xdg->base);
																																											  }
																																										  }

																																										  static void on_request_fullscreen(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, request_fullscreen);
																																											  if (t->xdg->base->surface->mapped) {
																																												  set_state(t, t->maximized, t->xdg->requested.fullscreen);
																																											  } else if (t->xdg->base->initialized) {
																																												  wlr_xdg_surface_schedule_configure(t->xdg->base);
																																											  }
																																										  }

																																										  static void on_request_minimize(struct wl_listener *l, void *data) {
																																											  struct toplevel *t = wl_container_of(l, t, request_minimize);
																																											  if (t->xdg->base->surface->mapped) minimize(t);
																																										  }

																																										  static void on_new_toplevel(struct wl_listener *l, void *data) {
																																											  struct server *s = wl_container_of(l, s, new_toplevel);
																																											  struct wlr_xdg_toplevel *xdg = data;

																																											  struct toplevel *t = calloc(1, sizeof(*t));
																																											  t->server = s;
																																											  t->xdg = xdg;
																																											  t->tree = wlr_scene_tree_create(s->windows);
																																											  t->tree->node.data = t;
																																											  t->frame = wlr_scene_buffer_create(t->tree, NULL);
																																											  t->surface_tree = wlr_scene_xdg_surface_create(t->tree, xdg->base);
																																											  xdg->base->data = t->surface_tree;	/* parent for popups and decorations */
																																											  wlr_scene_node_set_enabled(&t->tree->node, false);	/* hidden until mapped */

																																											  hook(&xdg->base->surface->events.map, &t->map, on_map);
																																											  hook(&xdg->base->surface->events.unmap, &t->unmap, on_unmap);
																																											  hook(&xdg->base->surface->events.commit, &t->commit, on_commit);
																																											  hook(&xdg->events.destroy, &t->destroy, on_toplevel_destroy);
																																											  hook(&xdg->events.set_title, &t->set_title, on_set_title);
																																											  hook(&xdg->events.request_move, &t->request_move, on_request_move);
																																											  hook(&xdg->events.request_resize, &t->request_resize, on_request_resize);
																																											  hook(&xdg->events.request_maximize, &t->request_maximize, on_request_maximize);
																																											  hook(&xdg->events.request_minimize, &t->request_minimize, on_request_minimize);
																																											  hook(&xdg->events.request_fullscreen, &t->request_fullscreen, on_request_fullscreen);
																																										  }

																																										  static void on_popup_commit(struct wl_listener *l, void *data) {
																																											  struct popup *p = wl_container_of(l, p, commit);
																																											  if (p->xdg->base->initial_commit) {
																																												  wlr_xdg_surface_schedule_configure(p->xdg->base);
																																											  }
																																										  }

																																										  static void on_popup_destroy(struct wl_listener *l, void *data) {
																																											  struct popup *p = wl_container_of(l, p, destroy);
																																											  wl_list_remove(&p->commit.link);
																																											  wl_list_remove(&p->destroy.link);
																																											  free(p);
																																										  }

																																										  static void on_new_popup(struct wl_listener *l, void *data) {
																																											  struct wlr_xdg_popup *xdg = data;
																																											  struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(xdg->parent);
																																											  if (!parent) return;

																																											  struct popup *p = calloc(1, sizeof(*p));
																																											  p->xdg = xdg;
																																											  xdg->base->data = wlr_scene_xdg_surface_create(parent->data, xdg->base);
																																											  hook(&xdg->base->surface->events.commit, &p->commit, on_popup_commit);
																																											  hook(&xdg->events.destroy, &p->destroy, on_popup_destroy);
																																										  }

																																										  /* --- decorations: enforce server-side titlebars when supported --- */

																																										  static void decoration_apply(struct decoration *d) {
																																											  if (d->wlr->toplevel->base->initialized) {
																																												  wlr_xdg_toplevel_decoration_v1_set_mode(d->wlr,
																																																						  WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
																																											  }
																																										  }

																																										  static void on_decoration_mode(struct wl_listener *l, void *data) {
																																											  struct decoration *d = wl_container_of(l, d, request_mode);
																																											  decoration_apply(d);
																																										  }

																																										  static void on_decoration_commit(struct wl_listener *l, void *data) {
																																											  struct decoration *d = wl_container_of(l, d, commit);
																																											  if (d->wlr->toplevel->base->initial_commit) decoration_apply(d);
																																										  }

																																										  static void on_decoration_destroy(struct wl_listener *l, void *data) {
																																											  struct decoration *d = wl_container_of(l, d, destroy);
																																											  wl_list_remove(&d->request_mode.link);
																																											  wl_list_remove(&d->commit.link);
																																											  wl_list_remove(&d->destroy.link);
																																											  free(d);
																																										  }

																																										  static void on_new_decoration(struct wl_listener *l, void *data) {
																																											  struct decoration *d = calloc(1, sizeof(*d));
																																											  d->wlr = data;
																																											  struct wlr_scene_tree *st = d->wlr->toplevel->base->data;
																																											  struct toplevel *t = st->node.parent->node.data;
																																											  t->ssd = true;
																																											  hook(&d->wlr->events.request_mode, &d->request_mode, on_decoration_mode);
																																											  hook(&d->wlr->toplevel->base->surface->events.commit, &d->commit, on_decoration_commit);
																																											  hook(&d->wlr->events.destroy, &d->destroy, on_decoration_destroy);
																																											  decoration_apply(d);
																																										  }

																																										  /* --- entry point --- */

																																										  int main(int argc, char *argv[]) {
																																											  wlr_log_init(WLR_INFO, NULL);
																																											  signal(SIGCHLD, SIG_IGN);	/* avoid zombie processes */
																																											  load_config();

																																											  static struct server s;	/* large struct (app list), keep off stack */
																																											  s.hover_btn = BTN_NONE;
																																											  s.volume_pct = 50;
																																											  sync_volume_state(&s);

																																											  s.display = wl_display_create();
																																											  s.backend = wlr_backend_autocreate(wl_display_get_event_loop(s.display), &s.session);
																																											  if (!s.backend) return 1;
																																											  s.renderer = wlr_renderer_autocreate(s.backend);
																																											  if (!s.renderer) return 1;
																																											  wlr_renderer_init_wl_display(s.renderer, s.display);
																																											  s.allocator = wlr_allocator_autocreate(s.backend, s.renderer);
																																											  if (!s.allocator) return 1;

																																											  wlr_compositor_create(s.display, 5, s.renderer);
																																											  wlr_subcompositor_create(s.display);
																																											  wlr_data_device_manager_create(s.display);

																																											  s.layout = wlr_output_layout_create(s.display);
																																											  s.scene = wlr_scene_create();
																																											  s.scene_layout = wlr_scene_attach_output_layout(s.scene, s.layout);
																																											  hook(&s.layout->events.change, &s.layout_change, on_layout_change);
																																											  hook(&s.backend->events.new_output, &s.new_output, on_new_output);

																																											  wl_list_init(&s.toplevels);
																																											  s.desktop = wlr_scene_rect_create(&s.scene->tree, 0, 0, col_desktop);
																																											  s.wallpaper = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  wlr_scene_node_set_enabled(&s.wallpaper->node, false);
																																											  wallpaper_load(&s);

																																											  s.windows = wlr_scene_tree_create(&s.scene->tree);
																																											  s.snap_preview = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  wlr_scene_node_set_enabled(&s.snap_preview->node, false);
																																											  s.pill = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  s.stats_pill = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  s.switcher = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  wlr_scene_node_set_enabled(&s.switcher->node, false);
																																											  s.launcher.node = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  wlr_scene_node_set_enabled(&s.launcher.node->node, false);
																																											  s.help = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  wlr_scene_node_set_enabled(&s.help->node, false);
																																											  s.vol_pill = wlr_scene_buffer_create(&s.scene->tree, NULL);
																																											  wlr_scene_node_set_enabled(&s.vol_pill->node, false);

																																											  get_cpu_usage(&s);
																																											  s.clock = wl_event_loop_add_timer(wl_display_get_event_loop(s.display), on_clock, &s);
																																											  wl_event_source_timer_update(s.clock, 2000);
																																											  s.anim_timer = wl_event_loop_add_timer(wl_display_get_event_loop(s.display), on_anim_tick, &s);
																																											  s.vol_timer = wl_event_loop_add_timer(wl_display_get_event_loop(s.display), on_vol_hide, &s);
																																											  setup_config_watch(&s);

																																											  struct wlr_xdg_shell *shell = wlr_xdg_shell_create(s.display, 3);
																																											  hook(&shell->events.new_toplevel, &s.new_toplevel, on_new_toplevel);
																																											  hook(&shell->events.new_popup, &s.new_popup, on_new_popup);
																																											  struct wlr_xdg_decoration_manager_v1 *deco =
																																											  wlr_xdg_decoration_manager_v1_create(s.display);
																																											  hook(&deco->events.new_toplevel_decoration, &s.new_decoration, on_new_decoration);

																																											  s.cursor = wlr_cursor_create();
																																											  wlr_cursor_attach_output_layout(s.cursor, s.layout);
																																											  s.cursor_mgr = wlr_xcursor_manager_create(NULL, cfg_cursor_size);
																																											  hook(&s.cursor->events.motion, &s.motion, on_motion);
																																											  hook(&s.cursor->events.motion_absolute, &s.motion_abs, on_motion_abs);
																																											  hook(&s.cursor->events.button, &s.button, on_button);
																																											  hook(&s.cursor->events.axis, &s.axis, on_axis);
																																											  hook(&s.cursor->events.frame, &s.frame, on_pointer_frame);

																																											  s.seat = wlr_seat_create(s.display, "seat0");
																																											  hook(&s.backend->events.new_input, &s.new_input, on_new_input);
																																											  hook(&s.seat->events.request_set_cursor, &s.request_cursor, on_request_cursor);
																																											  hook(&s.seat->events.request_set_selection, &s.request_selection, on_request_selection);
																																											  hook(&s.seat->pointer_state.events.focus_change, &s.focus_change, on_focus_change);

																																											  const char *socket = wl_display_add_socket_auto(s.display);
																																											  if (!socket || !wlr_backend_start(s.backend)) {
																																												  wlr_backend_destroy(s.backend);
																																												  wl_display_destroy(s.display);
																																												  return 1;
																																											  }
																																											  setenv("WAYLAND_DISPLAY", socket, true);
																																											  setenv("XDG_CURRENT_DESKTOP", "arqwm", true);
																																											  if (argc > 1) spawn(argv[1]);	/* optional startup command */

																																												  wlr_log(WLR_INFO, "arqwm running on WAYLAND_DISPLAY=%s", socket);
																																											  wl_display_run(s.display);

																																											  wl_display_destroy_clients(s.display);
																																											  wl_event_source_remove(s.clock);
																																											  if (s.anim_timer) wl_event_source_remove(s.anim_timer);
																																											  if (s.vol_timer) wl_event_source_remove(s.vol_timer);
																																											  if (s.inotify_src) wl_event_source_remove(s.inotify_src);
																																											  if (s.inotify_fd >= 0) close(s.inotify_fd);
																																											  if (s.wallpaper_img) cairo_surface_destroy(s.wallpaper_img);
																																											  struct wl_listener *all[] = {
																																												  &s.new_output, &s.layout_change, &s.new_input, &s.new_toplevel,
																																												  &s.new_popup, &s.new_decoration, &s.motion, &s.motion_abs, &s.button,
																																												  &s.axis, &s.frame, &s.request_cursor, &s.request_selection, &s.focus_change,
																																											  };
																																											  for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
																																												  wl_list_remove(&all[i]->link);
																																											  }
																																											  wlr_scene_node_destroy(&s.scene->tree.node);
																																											  wlr_xcursor_manager_destroy(s.cursor_mgr);
																																											  wlr_cursor_destroy(s.cursor);
																																											  wlr_allocator_destroy(s.allocator);
																																											  wlr_renderer_destroy(s.renderer);
																																											  wlr_backend_destroy(s.backend);
																																											  wl_display_destroy(s.display);
																																											  return 0;
																																										  }
