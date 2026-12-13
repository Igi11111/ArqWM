/*
 * arqwm - mały "stosowy" kompozytor Wayland w stylu Windows/Plasma, wlroots 0.20.
 * Belki tytułowe, pływające okna, pasek zadań. Oparty na tinywl (CC0).
 */
#define _GNU_SOURCE	/* strcasestr */
#include <cairo.h>
#include <dirent.h>
#include <drm_fourcc.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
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

/* --- konfiguracja --- */
#define CORNER    14
#define BTN_W     34
#define TOP_H     38	/* pas u góry zarezerwowany na zegar */
#define PILL_W    72
#define PILL_H    26
#define SWITCH_W  420
#define LAUNCH_W  480
#define SEARCH_H  44
#define ROW_H     30
#define ROWS      10
#define MAX_APPS  512
#define TERMINAL  "foot"	/* nadpisuje zmienna $TERMINAL */

/* --- konfiguracja z ~/.config/arqwm/config --- */

static const char default_config[] =
"# arqwm - po zmianie: Alt+Shift+R\n"
"\n"
"radius       = 12\n"
"border       = 4\n"
"title_height = 30\n"
"\n"
"desktop     = #121213\n"
"title       = #212123\n"
"title_focus = #333336\n"
"accent      = #4d4d52\n"
"panel       = #262629\n"
"text        = #f2f2f2\n"
"\n"
"# zmienne środowiskowe dla uruchamianych programów (motyw!)\n"
"env.GTK_THEME = Adwaita:dark\n"
"env.QT_QPA_PLATFORMTHEME = kde\n"
"env.XKB_DEFAULT_LAYOUT = pl\n"
"env.TERMINAL = foot\n";

static int cfg_radius, cfg_border, cfg_title;
static float col_desktop[4], col_normal[4], col_focus[4], col_accent[4],
col_panel[4], col_text[4];

static const struct { const char *key; int *value, min, max; } int_keys[] = {
	{ "radius", &cfg_radius, 0, 24 },
	{ "border", &cfg_border, 1, 16 },
	{ "title_height", &cfg_title, 20, 60 },
};
static const struct { const char *key; float *value; } color_keys[] = {
	{ "desktop", col_desktop }, { "title", col_normal },
	{ "title_focus", col_focus }, { "accent", col_accent },
	{ "panel", col_panel }, { "text", col_text },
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
	if (line[0] == '#' || !eq) return;	/* '#' tylko na początku = komentarz */
		*eq = '\0';
	char *key = trim(line), *val = trim(eq + 1);
	if (!strncmp(key, "env.", 4)) {
		setenv(key + 4, val, 1);
		return;
	}
	for (size_t i = 0; i < sizeof(int_keys) / sizeof(int_keys[0]); i++) {
		if (strcmp(key, int_keys[i].key)) continue;
		int v = atoi(val);
		v = v < int_keys[i].min ? int_keys[i].min : v;
		*int_keys[i].value = v > int_keys[i].max ? int_keys[i].max : v;
	}
	for (size_t i = 0; i < sizeof(color_keys) / sizeof(color_keys[0]); i++) {
		unsigned r, g, b;
		if (strcmp(key, color_keys[i].key) ||
			sscanf(val, "#%2x%2x%2x", &r, &g, &b) != 3) continue;
		float *c = color_keys[i].value;
		c[0] = r / 255.f;
		c[1] = g / 255.f;
		c[2] = b / 255.f;
		c[3] = 1.f;
	}
}

static void load_config(void) {
	/* najpierw domyślne, potem plik użytkownika je nadpisuje */
	char defaults[sizeof(default_config)];
	memcpy(defaults, default_config, sizeof(defaults));
	for (char *l = strtok(defaults, "\n"); l; l = strtok(NULL, "\n")) {
		config_line(l);
	}

	const char *home = getenv("HOME"), *xdg = getenv("XDG_CONFIG_HOME");
	if (!home) return;
	char dir[900], path[1024];
	if (xdg && *xdg) snprintf(dir, sizeof(dir), "%s", xdg);
	else snprintf(dir, sizeof(dir), "%s/.config", home);
	mkdir(dir, 0755);
	snprintf(path, sizeof(path), "%s/arqwm", dir);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/arqwm/config", dir);

	FILE *f = fopen(path, "r");
	if (!f) {		/* pierwsze uruchomienie: zapisz wzór */
		f = fopen(path, "wx");
		if (f) {
			fputs(default_config, f);
			fclose(f);
		}
		return;
	}
	char line[1024];
	while (fgets(line, sizeof(line), f)) config_line(line);
	fclose(f);
}

enum grab { GRAB_NONE, GRAB_MOVE, GRAB_RESIZE };

struct app {
	char id[256], name[128], exec[512];
	bool terminal, hidden;
};

struct launcher {
	struct wlr_scene_buffer *node;
	struct app apps[MAX_APPS];
	int napps;
	int match[MAX_APPS];	/* indeksy pasujących */
	int nmatch, sel, top;
	char query[128];
};

struct server {
	struct wl_display *display;
	struct wlr_backend *backend;
	struct wlr_session *session;	/* NULL przy uruchomieniu zagnieżdżonym */
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_output_layout *layout;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wlr_seat *seat;

	/* warstwy od dołu */
	struct wlr_scene_rect *desktop;
	struct wlr_scene_tree *windows;
	struct wlr_scene_buffer *pill, *switcher;
	int switch_sel;
	struct launcher launcher;
	bool super_tap;
	bool super_left, super_right; /* fizyczny stan klawiszy Super (evdev) */
	struct wl_event_source *clock;

	struct wl_list toplevels;	/* stos: pierwszy = na wierzchu */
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
	struct wlr_scene_buffer *frame;	/* zaokrąglona ramka z belką */
	int x, y, cw, ch;		/* róg ramki i rozmiar zawartości */
	struct wlr_box saved;		/* x, y ramki + rozmiar zawartości */
	bool ssd, maximized, fullscreen, minimized;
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


/* --- lista aplikacji z plików .desktop --- */

/* usuwa z Exec= kody %f, %U itd. */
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
	bool in_entry = false, is_app = false, localized = false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '[') {
			in_entry = strcmp(line, "[Desktop Entry]") == 0;
			continue;
		}
		if (!in_entry) continue;
		if (!strncmp(line, "Name[pl]=", 9)) {
			snprintf(a->name, sizeof(a->name), "%s", line + 9);
			localized = true;
		} else if (!strncmp(line, "Name=", 5) && !localized) {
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
		/* wcześniejszy katalog (np. ~/.local) przesłania późniejsze */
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
	/* pozycja bez exec = wylogowanie */
	l->apps[l->napps++] = (struct app){ .name = "Wyloguj" };
}

/* najpierw nazwy zaczynające się od wpisanego tekstu, potem zawierające */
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

/* --- rysowanie (cairo -> wlr_buffer) --- */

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

						 static void rounded(cairo_t *cr, double x, double y, double w, double h,
											 double r, const float col[4]) {
							 const double q = 1.5707963267948966;	/* 90 stopni */
							 cairo_new_sub_path(cr);
							 cairo_arc(cr, x + w - r, y + r, r, -q, 0);
							 cairo_arc(cr, x + w - r, y + h - r, r, 0, q);
							 cairo_arc(cr, x + r, y + h - r, r, q, 2 * q);
							 cairo_arc(cr, x + r, y + r, r, 2 * q, 3 * q);
							 cairo_close_path(cr);
							 cairo_set_source_rgb(cr, col[0], col[1], col[2]);
							 cairo_fill(cr);
											 }

											 /* radius > 0: tło z zaokrąglonymi rogami, reszta przezroczysta */
											 static cairo_t *canvas_new(struct canvas **out, int w, int h, const float bg[4],
																		int radius) {
												 struct canvas *c = calloc(1, sizeof(*c));
												 wlr_buffer_init(&c->base, &canvas_impl, w, h);
												 c->surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
												 cairo_t *cr = cairo_create(c->surface);
												 if (radius) {
													 rounded(cr, 0, 0, w, h, radius, bg);
												 } else {
													 cairo_set_source_rgb(cr, bg[0], bg[1], bg[2]);
													 cairo_paint(cr);
												 }
												 cairo_select_font_face(cr, "sans-serif",
																		CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
												 cairo_set_font_size(cr, 13);
												 *out = c;
												 return cr;
																		}

																		static void canvas_show(struct wlr_scene_buffer *node, struct canvas *c, cairo_t *cr) {
																			cairo_destroy(cr);
																			cairo_surface_flush(c->surface);
																			wlr_scene_buffer_set_buffer(node, &c->base);
																			wlr_buffer_drop(&c->base);
																		}

																		/* tekst wyśrodkowany w pionie, przycięty do szerokości w */
																		static void text(cairo_t *cr, const char *str, int x, int y, int w, int h) {
																			if (w <= 0) return;
																			cairo_save(cr);
																			cairo_rectangle(cr, x, y, w, h);
																			cairo_clip(cr);
																			cairo_set_source_rgb(cr, col_text[0], col_text[1], col_text[2]);
																			cairo_move_to(cr, x, y + h / 2 + 5);
																			cairo_show_text(cr, str ? str : "(bez nazwy)");
																			cairo_restore(cr);
																		}

																		/* --- ramki okien --- */

																		static void insets(struct toplevel *t, int *bw, int *th) {
																			int b = cfg_border;
																			/* rogi zawartości muszą się zmieścić w zaokrągleniu ramki */
																			int need = (cfg_radius * 3 + 9) / 10;
																			if (b < need) b = need;
																			*bw = t->ssd && !t->maximized && !t->fullscreen ? b : 0;
																			*th = t->ssd && !t->fullscreen ? cfg_title : 0;
																		}

																		static void decorate(struct toplevel *t) {
																			int bw, th;
																			insets(t, &bw, &th);
																			const float *bg = t == t->server->focused ? col_focus : col_normal;

																			wlr_scene_node_set_position(&t->tree->node, t->x, t->y);
																			wlr_scene_node_set_position(&t->surface_tree->node, bw, bw + th);
																			wlr_scene_node_set_enabled(&t->frame->node, th > 0 && t->cw > 0 && t->ch > 0);
																			if (!th || t->cw <= 0 || t->ch <= 0) return;

																			struct canvas *c;
																			cairo_t *cr = canvas_new(&c, t->cw + 2 * bw, t->ch + th + 2 * bw, bg,
																									 bw ? cfg_radius : 0);
																			text(cr, t->xdg->title, bw + 8, bw, t->cw - 3 * BTN_W - 16, th);
																			const char *btn[3] = { "–", "□", "×" };
																			for (int i = 0; i < 3; i++) {
																				text(cr, btn[i], bw + t->cw - (3 - i) * BTN_W + 13, bw, BTN_W - 13, th);
																			}
																			canvas_show(t->frame, c, cr);
																		}

																		/* --- zegar i przełącznik okien --- */

																		static void clock_draw(struct server *s) {
																			if (s->screen.width <= 0) return;
																			bool hidden = s->focused && s->focused->fullscreen;
																			wlr_scene_node_set_enabled(&s->pill->node, !hidden);
																			wlr_scene_node_set_position(&s->pill->node,
																										s->screen.x + s->screen.width - PILL_W - 8,
											   s->screen.y + (TOP_H - PILL_H) / 2);

																			char now[8];
																			time_t tt = time(NULL);
																			strftime(now, sizeof(now), "%H:%M", localtime(&tt));
																			struct canvas *c;
																			cairo_t *cr = canvas_new(&c, PILL_W, PILL_H, col_panel, PILL_H / 2);
																			cairo_text_extents_t ext;
																			cairo_text_extents(cr, now, &ext);
																			int x = (PILL_W - ext.x_advance) / 2;
																			text(cr, now, x, 0, PILL_W - x, PILL_H);
																			canvas_show(s->pill, c, cr);
																		}

																		static bool switcher_open(struct server *s) {
																			return s->switcher->node.enabled;
																		}

																		static void switcher_draw(struct server *s) {
																			int n = wl_list_length(&s->toplevels);
																			int rows = n < ROWS ? n : ROWS;
																			int first = s->switch_sel >= rows ? s->switch_sel - rows + 1 : 0;
																			int h = rows * ROW_H + 16;

																			struct canvas *c;
																			cairo_t *cr = canvas_new(&c, SWITCH_W, h, col_panel, 12);
																			int i = 0;
																			struct toplevel *t;
																			wl_list_for_each(t, &s->toplevels, link) {
																				if (i >= first && i < first + rows) {
																					int y = 8 + (i - first) * ROW_H;
																					if (i == s->switch_sel) {
																						rounded(cr, 8, y, SWITCH_W - 16, ROW_H, 8, col_accent);
																					}
																					char line[256];
																					snprintf(line, sizeof(line), "%s  —  %s",
																							 t->xdg->app_id ? t->xdg->app_id : "?",
							  t->xdg->title ? t->xdg->title : "");
																					text(cr, line, 20, y, SWITCH_W - 40, ROW_H);
																				}
																				i++;
																			}
																			wlr_scene_node_set_position(&s->switcher->node,
																										s->screen.x + (s->screen.width - SWITCH_W) / 2,
																										s->screen.y + (s->screen.height - h) / 2);
																			canvas_show(s->switcher, c, cr);
																			wlr_scene_node_set_enabled(&s->switcher->node, true);
																		}

																		/* --- launcher --- */

																		static void launcher_draw(struct server *s) {
																			struct launcher *l = &s->launcher;
																			int h = SEARCH_H + ROWS * ROW_H;
																			wlr_scene_node_set_position(&l->node->node,
																										s->screen.x + (s->screen.width - LAUNCH_W) / 2,
																										s->screen.y + (s->screen.height - h) / 3);

																			struct canvas *c;
																			cairo_t *cr = canvas_new(&c, LAUNCH_W, h + 8, col_panel, 14);
																			rounded(cr, 8, 8, LAUNCH_W - 16, SEARCH_H - 14, 8, col_desktop);
																			char line[160];
																			snprintf(line, sizeof(line), "%s|", l->query);
																			text(cr, l->query[0] ? line : "|  pisz, aby szukać", 20, 1, LAUNCH_W - 32, SEARCH_H);

																			for (int i = 0; i < ROWS && l->top + i < l->nmatch; i++) {
																				int y = SEARCH_H + i * ROW_H;
																				if (l->top + i == l->sel) {
																					rounded(cr, 8, y, LAUNCH_W - 16, ROW_H, 8, col_accent);
																				}
																				text(cr, l->apps[l->match[l->top + i]].name, 20, y, LAUNCH_W - 32, ROW_H);
																			}
																			canvas_show(l->node, c, cr);
																		}

																		static bool launcher_open(struct server *s) {
																			return s->launcher.node->node.enabled;
																		}

																		static void launcher_show(struct server *s) {
																			struct launcher *l = &s->launcher;
																			load_apps(l);
																			l->query[0] = '\0';
																			filter_apps(l);
																			wlr_seat_keyboard_notify_clear_focus(s->seat);	/* klawisze idą do nas */
																			wlr_scene_node_set_enabled(&l->node->node, true);
																			launcher_draw(s);
																			wlr_log(WLR_INFO, "ARQ launcher otwarty x=%d y=%d", l->node->node.x, l->node->node.y);
																		}

																		static void focus(struct server *s, struct toplevel *t);

																		/* zamyka i oddaje klawiaturę oknu */
																		static void launcher_hide(struct server *s) {
																			wlr_scene_node_set_enabled(&s->launcher.node->node, false);
																			focus(s, s->focused);
																		}

																		static void launcher_move(struct server *s, int d) {
																			struct launcher *l = &s->launcher;
																			if (!l->nmatch) return;
																			l->sel = (l->sel + d + l->nmatch) % l->nmatch;
																			if (l->sel < l->top) l->top = l->sel;
																			if (l->sel >= l->top + ROWS) l->top = l->sel - ROWS + 1;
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
																					/* cofnij cały znak UTF-8, nie jeden bajt */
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
																			wl_event_source_timer_update(s->clock, 5000);
																			return 0;
																		}

																		/* --- fokus i stany okien --- */

																		static void focus(struct server *s, struct toplevel *t) {
																			struct toplevel *prev = s->focused;
																			s->focused = t;
																			if (launcher_open(s)) wlr_log(WLR_INFO, "ARQ launcher zamknięty przez focus()");
																			wlr_scene_node_set_enabled(&s->launcher.node->node, false);
																			wlr_scene_node_set_enabled(&s->switcher->node, false);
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
																			wlr_scene_node_set_enabled(&t->tree->node, false);
																			/* na koniec stosu, żeby Alt+Tab trafiał na nie ostatnie */
																			wl_list_remove(&t->link);
																			wl_list_insert(t->server->toplevels.prev, &t->link);
																			focus_next(t->server);
																		}

																		static void set_state(struct toplevel *t, bool maximized, bool fullscreen) {
																			struct server *s = t->server;
																			if (!t->maximized && !t->fullscreen) {
																				t->saved = (struct wlr_box){ t->x, t->y, t->cw, t->ch };
																			}
																			t->maximized = maximized;
																			t->fullscreen = fullscreen;
																			wlr_xdg_toplevel_set_maximized(t->xdg, maximized);
																			wlr_xdg_toplevel_set_fullscreen(t->xdg, fullscreen);

																			int bw, th, w = t->saved.width, h = t->saved.height;
																			insets(t, &bw, &th);
																			if (fullscreen || maximized) {
																				t->x = s->screen.x;
																				t->y = s->screen.y + (fullscreen ? 0 : TOP_H);
																				w = s->screen.width;
																				h = s->screen.height - (fullscreen ? 0 : TOP_H + th);
																			} else {
																				t->x = t->saved.x;
																				t->y = t->saved.y;
																			}
																			wlr_xdg_toplevel_set_size(t->xdg, w, h);
																			decorate(t);
																			clock_draw(s);
																		}

																		static void begin_grab(struct toplevel *t, enum grab grab, uint32_t edges) {
																			struct server *s = t->server;
																			if (t->fullscreen) return;
																			if (t->maximized && grab == GRAB_RESIZE) return;
																			s->grab = grab;
																			s->grabbed = t;
																			s->edges = edges;
																			s->grab_x = s->cursor->x;
																			s->grab_y = s->cursor->y;
																			s->grab_box = (struct wlr_box){ t->x, t->y, t->cw, t->ch };
																		}

																		static void process_grab(struct server *s) {
																			struct toplevel *t = s->grabbed;
																			int dx = s->cursor->x - s->grab_x, dy = s->cursor->y - s->grab_y;
																			struct wlr_box b = s->grab_box;

																			if (s->grab == GRAB_MOVE) {
																				if (t->maximized) {
																					/* przywróć dopiero po ruchu, żeby działał dwuklik */
																					if (abs(dx) + abs(dy) < 6) return;
																					t->saved.x = s->cursor->x - t->saved.width / 2;
																					t->saved.y = s->screen.y + TOP_H;
																					set_state(t, false, false);
																					s->grab_x = s->cursor->x;
																					s->grab_y = s->cursor->y;
																					s->grab_box.x = t->x;
																					s->grab_box.y = t->y;
																					return;
																				}
																				t->x = b.x + dx;
																				int top = s->screen.y + TOP_H;
																				t->y = b.y + dy < top ? top : b.y + dy;
																				wlr_scene_node_set_position(&t->tree->node, t->x, t->y);
																				return;
																			}
																			int w = b.width, h = b.height;
																			if (s->edges & WLR_EDGE_LEFT) w -= dx;
																			if (s->edges & WLR_EDGE_RIGHT) w += dx;
																			if (s->edges & WLR_EDGE_TOP) h -= dy;
																			if (s->edges & WLR_EDGE_BOTTOM) h += dy;
																			wlr_xdg_toplevel_set_size(t->xdg, w < 160 ? 160 : w, h < 80 ? 80 : h);
																		}

																		/* --- klawiatura: Super albo Alt --- */

																		static void reload_config(struct server *s) {
																			load_config();
																			wlr_scene_rect_set_color(s->desktop, col_desktop);
																			struct toplevel *t;
																			wl_list_for_each(t, &s->toplevels, link) {
																				if (t->maximized || t->fullscreen) set_state(t, t->maximized, t->fullscreen);
																				else decorate(t);
																			}
																			clock_draw(s);
																		}

																		/* klawisz Windows czytany fizycznie, niezależnie od ustawień XKB */
																		static bool super_held(struct server *s, struct wlr_keyboard *kb) {
																			/* Stan fizyczny śledzimy z surowych eventów evdev. */
																			return s->super_left || s->super_right ||
																			(wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_LOGO) != 0;
																		}

																		static bool mod_held(struct server *s, struct wlr_keyboard *kb) {
																			return super_held(s, kb) ||
																			(wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_ALT) != 0;
																		}

																		static bool keybinding(struct server *s, xkb_keysym_t sym, bool shift, bool super) {
																			struct toplevel *f = s->focused;
																			switch (sym) {
																				case XKB_KEY_d:		/* tylko Super: Alt+D zostaje dla aplikacji */
																					if (!super) return false;
																					/* fall through */
																					case XKB_KEY_space:
																						if (launcher_open(s)) launcher_hide(s);
																						else launcher_show(s);
																						return true;
																					case XKB_KEY_Tab: {	/* wybór trwa, dopóki trzymasz Alt/Super */
																						int n = wl_list_length(&s->toplevels);
																						if (!n) return true;
																						if (!switcher_open(s)) s->switch_sel = 0;
																						/* bez aktywnego okna pierwsze Tab wskazuje pierwsze z listy */
																						if (switcher_open(s) || f) {
																							s->switch_sel = (s->switch_sel + (shift ? n - 1 : 1)) % n;
																						}
																						switcher_draw(s);
																						return true;
																					}
																					case XKB_KEY_Escape:
																						if (!switcher_open(s)) return false;
																						wlr_scene_node_set_enabled(&s->switcher->node, false);
																				return true;
																					case XKB_KEY_F4:
																						if (f) wlr_xdg_toplevel_send_close(f->xdg);
																						return true;
																					case XKB_KEY_Return: {
																						const char *term = getenv("TERMINAL");
																						spawn(term ? term : TERMINAL);
																						return true;
																					}
																					case XKB_KEY_Up:
																						if (f) set_state(f, true, false);
																						return true;
																					case XKB_KEY_Down:
																						if (!f) return false;
																						if (f->maximized || f->fullscreen) set_state(f, false, false);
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
																			/* Super rozpoznajemy po kodzie evdev ALBO po symbolu XKB (przemapowane klawiatury). */
																			bool is_left = ev->keycode == KEY_LEFTMETA || sym == XKB_KEY_Super_L;
																			bool is_right = ev->keycode == KEY_RIGHTMETA || sym == XKB_KEY_Super_R;
																			bool is_super = is_left || is_right;
																			if (is_left)
																				s->super_left = ev->state == WL_KEYBOARD_KEY_STATE_PRESSED;
																			if (is_right)
																				s->super_right = ev->state == WL_KEYBOARD_KEY_STATE_PRESSED;

																			if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
																				s->super_tap = is_super;
																				for (int i = 0; i < n; i++) {	/* Ctrl+Alt+Fn: przełączanie TTY */
																					if (s->session && syms[i] >= XKB_KEY_XF86Switch_VT_1 &&
																						syms[i] <= XKB_KEY_XF86Switch_VT_12) {
																						wlr_session_change_vt(s->session, syms[i] - XKB_KEY_XF86Switch_VT_1 + 1);
																					handled = true;
																						}
																				}
																				uint32_t mods = wlr_keyboard_get_modifiers(k->wlr);
																				/* diagnostyka: tylko skróty z Super/Alt, zwykłego pisania nie zapisujemy */
																				if (is_super || mod_held(s, k->wlr)) {
																					char name[64] = "?";
																					xkb_keysym_get_name(sym, name, sizeof(name));
																					wlr_log(WLR_INFO, "ARQ klawisz=%s kod=%u mods=0x%x okno=%s launcher=%d",
																							name, ev->keycode, mods,
							 s->focused && s->focused->xdg->app_id ?
							 s->focused->xdg->app_id : "brak", launcher_open(s));
																				}
																				if (!handled && mod_held(s, k->wlr)) {
																					/* symbole bez Shift */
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
																						/* pusty pulpit: wystarczy zacząć pisać */
																						launcher_show(s);
																						launcher_type(s, utf8);
																						handled = true;
																					}
																				}
																			} else if (switcher_open(s) && !mod_held(s, k->wlr)) {
																				switcher_commit(s);
																			} else if (is_super && s->super_tap) {	/* samo stuknięcie Super */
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
																				wlr_keyboard_set_repeat_info(k->wlr, 25, 600);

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

																		/* --- mysz --- */

																		/* Zwraca węzeł pod kursorem; *win = okno, do którego należy (lub NULL). */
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

																											  static void pointer_update(struct server *s, uint32_t time) {
																												  if (s->grab != GRAB_NONE) {
																													  process_grab(s);
																													  return;
																												  }
																												  double sx, sy;
																												  struct toplevel *t;
																												  struct wlr_surface *surface;
																												  node_at(s, &t, &surface, &sx, &sy);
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

																											  /* true = kliknięcie obsłużone przez WM i nie trafia do aplikacji */
																											  static bool click(struct server *s, struct wlr_pointer_button_event *ev) {
																												  double sx, sy;
																												  struct toplevel *t;
																												  struct wlr_surface *surface;
																												  struct wlr_scene_node *node = node_at(s, &t, &surface, &sx, &sy);

																												  s->super_tap = false;
																												  if (launcher_open(s)) {
																													  if (node == &s->launcher.node->node) {
																														  struct launcher *l = &s->launcher;
																														  int i = l->top + ((int)sy - SEARCH_H) / ROW_H;
																														  if (sy >= SEARCH_H && i < l->nmatch && i < l->top + ROWS && ev->button == BTN_LEFT) {
																															  l->sel = i;
																															  launcher_run(s);
																														  }
																														  return true;
																													  }
																													  launcher_hide(s);
																												  }
																												  if (node && node == &s->pill->node) return true;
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
																												  int x = sx - bw, y = sy - bw;	/* względem wnętrza ramki */

																												  if (x >= 0 && x < t->cw && y >= 0 && y < th) {	/* belka */
																													  if (x >= t->cw - BTN_W) {
																														  wlr_xdg_toplevel_send_close(t->xdg);
																													  } else if (x >= t->cw - 2 * BTN_W) {
																														  set_state(t, !t->maximized, false);
																													  } else if (x >= t->cw - 3 * BTN_W) {
																														  minimize(t);
																													  } else if (s->last_click == t && ev->time_msec - s->last_click_time < 400) {
																														  s->last_click = NULL;
																														  set_state(t, !t->maximized, false);
																													  } else {
																														  s->last_click = t;
																														  s->last_click_time = ev->time_msec;
																														  begin_grab(t, GRAB_MOVE, 0);
																													  }
																												  } else if (bw) {	/* krawędzie */
																													  int w = t->cw + 2 * bw, h = t->ch + th + 2 * bw;
																													  uint32_t edges = 0;
																													  if (sx < CORNER) edges |= WLR_EDGE_LEFT;
																													  if (sx > w - CORNER) edges |= WLR_EDGE_RIGHT;
																													  if (sy < bw) edges |= WLR_EDGE_TOP;
																													  if (sy > h - CORNER) edges |= WLR_EDGE_BOTTOM;
																													  if (edges) begin_grab(t, GRAB_RESIZE, edges);
																												  }
																												  return true;
																											  }

																											  static void on_button(struct wl_listener *l, void *data) {
																												  struct server *s = wl_container_of(l, s, button);
																												  struct wlr_pointer_button_event *ev = data;
																												  if (ev->state == WL_POINTER_BUTTON_STATE_PRESSED) {
																													  if (click(s, ev)) {
																														  s->swallow = ev->button;	/* zwolnienie też połykamy */
																														  return;
																													  }
																												  } else {
																													  s->grab = GRAB_NONE;
																													  s->grabbed = NULL;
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

																											  /* --- monitory --- */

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
																												  wlr_scene_node_set_position(&s->desktop->node, all.x, all.y);
																												  wlr_scene_rect_set_size(s->desktop, all.width, all.height);
																												  clock_draw(s);
																												  struct toplevel *t;
																												  wl_list_for_each(t, &s->toplevels, link) {
																													  if (t->maximized || t->fullscreen) set_state(t, t->maximized, t->fullscreen);
																												  }
																											  }

																											  /* --- okna --- */

																											  static void on_map(struct wl_listener *l, void *data) {
																												  struct toplevel *t = wl_container_of(l, t, map);
																												  struct server *s = t->server;
																												  struct wlr_box *geo = &t->xdg->base->geometry;
																												  int bw, th;
																												  insets(t, &bw, &th);

																												  int maxw = s->screen.width - 2 * bw;
																												  int maxh = s->screen.height - TOP_H - th - 2 * bw;
																												  t->cw = geo->width < maxw ? geo->width : maxw;
																												  t->ch = geo->height < maxh ? geo->height : maxh;
																												  if (t->cw != geo->width || t->ch != geo->height) {
																													  wlr_xdg_toplevel_set_size(t->xdg, t->cw, t->ch);
																												  }
																												  int off = 30 * (s->cascade++ % 8);
																												  t->x = s->screen.x + (maxw - t->cw) / 4 + off;
																												  t->y = s->screen.y + TOP_H + (maxh - t->ch) / 4 + off;

																												  wl_list_insert(&s->toplevels, &t->link);
																												  focus(s, t);
																												  if (t->xdg->requested.maximized || t->xdg->requested.fullscreen) {
																													  set_state(t, t->xdg->requested.maximized, t->xdg->requested.fullscreen);
																												  }
																											  }

																											  static void on_unmap(struct wl_listener *l, void *data) {
																												  struct toplevel *t = wl_container_of(l, t, unmap);
																												  struct server *s = t->server;
																												  if (s->grabbed == t) {
																													  s->grab = GRAB_NONE;
																													  s->grabbed = NULL;
																												  }
																												  if (s->last_click == t) s->last_click = NULL;
																												  wl_list_remove(&t->link);
																												  wlr_scene_node_set_enabled(&s->switcher->node, false);
																												  wlr_scene_node_set_enabled(&t->tree->node, false);
																												  t->maximized = t->fullscreen = t->minimized = false;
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
																													  /* przy ciągnięciu lewej/górnej krawędzi przeciwna zostaje w miejscu */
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

																											  /* żądania od aplikacji z własnymi belkami (np. GTK) */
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
																												  xdg->base->data = t->surface_tree;	/* rodzic dla popupów i dekoracji */
																												  wlr_scene_node_set_enabled(&t->tree->node, false);	/* do czasu map */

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

																											  /* --- dekoracje: kto obsługuje ten protokół, dostaje belkę od nas --- */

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

																											  /* --- start --- */

																											  int main(int argc, char *argv[]) {
																												  wlr_log_init(WLR_INFO, NULL);
																												  signal(SIGCHLD, SIG_IGN);	/* bez zombie */
																												  load_config();

																												  static struct server s;	/* duża (lista aplikacji), więc nie na stosie */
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
																												  s.windows = wlr_scene_tree_create(&s.scene->tree);
																												  s.pill = wlr_scene_buffer_create(&s.scene->tree, NULL);
																												  s.switcher = wlr_scene_buffer_create(&s.scene->tree, NULL);
																												  wlr_scene_node_set_enabled(&s.switcher->node, false);
																												  s.launcher.node = wlr_scene_buffer_create(&s.scene->tree, NULL);
																												  wlr_scene_node_set_enabled(&s.launcher.node->node, false);
																												  s.clock = wl_event_loop_add_timer(wl_display_get_event_loop(s.display), on_clock, &s);
																												  wl_event_source_timer_update(s.clock, 5000);
																												  struct wlr_xdg_shell *shell = wlr_xdg_shell_create(s.display, 3);
																												  hook(&shell->events.new_toplevel, &s.new_toplevel, on_new_toplevel);
																												  hook(&shell->events.new_popup, &s.new_popup, on_new_popup);
																												  struct wlr_xdg_decoration_manager_v1 *deco =
																												  wlr_xdg_decoration_manager_v1_create(s.display);
																												  hook(&deco->events.new_toplevel_decoration, &s.new_decoration, on_new_decoration);

																												  s.cursor = wlr_cursor_create();
																												  wlr_cursor_attach_output_layout(s.cursor, s.layout);
																												  s.cursor_mgr = wlr_xcursor_manager_create(NULL, 24);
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
																												  if (argc > 1) spawn(argv[1]);	/* opcjonalna komenda startowa */

																													  wlr_log(WLR_INFO, "arqwm działa na WAYLAND_DISPLAY=%s", socket);
																												  wl_display_run(s.display);

																												  wl_display_destroy_clients(s.display);
																												  wl_event_source_remove(s.clock);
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
