/*
 * Copyright © 2011 Kristian Høgsberg
 * Copyright © 2011 Collabora, Ltd.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include "config.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <math.h>
#include <cairo.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <linux/input.h>
#include <libgen.h>
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <time.h>
#include <assert.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <wayland-client.h>

#include <libweston/config-parser.h>
#include <libweston/zalloc.h>
#include "shared/helpers.h"
#include "shared/xalloc.h"
#include "shared/cairo-util.h"
#include "shared/file-util.h"
#include "shared/process-util.h"
#include "shared/timespec-util.h"

#include "window.h"

#include "single-pixel-buffer-v1-client-protocol.h"
#include "tablet-unstable-v2-client-protocol.h"
#include "weston-desktop-shell-client-protocol.h"

#define DEFAULT_CLOCK_FORMAT CLOCK_FORMAT_MINUTES
#define DEFAULT_SPACING 10
#define XV6_DESKTOP_DIR "/root/desktop"
#define XV6_DESKTOP_ICON_MAX 128
#define XV6_DESKTOP_ICON_W 80
#define XV6_DESKTOP_ICON_H 92
#define XV6_DESKTOP_ICON_PAD_X 28
#define XV6_DESKTOP_ICON_PAD_Y 36
#define XV6_DESKTOP_ICON_STEP_X 112
#define XV6_DESKTOP_ICON_STEP_Y 116
#define XV6_PANEL_LOGO_PAD 6
#ifndef ARRAY_LENGTH
#define ARRAY_LENGTH(a) (sizeof(a) / sizeof((a)[0]))
#endif

enum desktop_icon_kind {
	DESKTOP_ICON_FILE,
	DESKTOP_ICON_EXEC,
	DESKTOP_ICON_SHORTCUT,
	DESKTOP_ICON_DIR,
	DESKTOP_ICON_TERMINAL,
	DESKTOP_ICON_FILEMGR,
	DESKTOP_ICON_BROWSER,
	DESKTOP_ICON_PYTHON,
	DESKTOP_ICON_EDITOR,
	DESKTOP_ICON_GAME,
	DESKTOP_ICON_GL,
	DESKTOP_ICON_X11,
	DESKTOP_ICON_GTK,
	DESKTOP_ICON_SETTINGS,
	DESKTOP_ICON_TEXT,
	DESKTOP_ICON_IMAGE,
	DESKTOP_ICON_ARCHIVE,
	DESKTOP_ICON_MEDIA,
};

struct desktop_icon {
	char name[96];
	char path[PATH_MAX];
	char target_path[PATH_MAX];
	char exec_path[PATH_MAX];
	char exec_arg[PATH_MAX];
	enum desktop_icon_kind kind;
	int x;
	int y;
	int w;
	int h;
	char icon_char;
	uint32_t icon_color;
};

enum clock_format {
	CLOCK_FORMAT_MINUTES,
	CLOCK_FORMAT_SECONDS,
	CLOCK_FORMAT_MINUTES_24H,
	CLOCK_FORMAT_SECONDS_24H,
	CLOCK_FORMAT_NONE
};

struct desktop {
	struct display *display;
	struct weston_desktop_shell *shell;
	struct unlock_dialog *unlock_dialog;
	struct task unlock_task;
	struct wl_list outputs;
	struct wl_list task_list;

	int want_panel;
	bool want_background;
	enum weston_desktop_shell_panel_position panel_position;
	enum clock_format clock_format;

	struct window *grab_window;
	struct widget *grab_widget;

	struct weston_config *config;
	bool locking;

	enum cursor_type grab_cursor;

	int painted;
};

struct surface {
	void (*configure)(void *data,
			  struct weston_desktop_shell *desktop_shell,
			  uint32_t edges, struct window *window,
			  int32_t width, int32_t height);
};

struct output;

struct panel {
	struct surface base;

	struct output *owner;
	struct desktop *desktop;

	struct window *window;
	struct widget *widget;
	struct wl_list launcher_list;
	struct panel_network *network;
	struct panel_clock *clock;
	int painted;
	int task_x, task_y, task_width, task_height;
	bool has_hovered_task;
	uint32_t hovered_task_id;
	enum weston_desktop_shell_panel_position panel_position;
	enum clock_format clock_format;
	uint32_t color;
};

struct panel_task {
	uint32_t id;
	char *title;
	bool active;
	struct wl_list link;
};

struct background {
	struct surface base;

	struct output *owner;

	struct window *window;
	struct widget *widget;
	int painted;

	char *image;
	int type;
	uint32_t color;
	bool desktop_icons_enabled;
	int icon_count;
	int selected_icon;
	int hovered_icon;
	int pointer_x;
	int pointer_y;
	uint32_t last_click_time;
	int last_click_icon;
	struct desktop_icon icons[XV6_DESKTOP_ICON_MAX];
};

struct output {
	struct wl_output *output;
	uint32_t server_output_id;
	struct wl_list link;

	int x;
	int y;
	struct panel *panel;
	struct background *background;
};

struct panel_launcher {
	struct widget *widget;
	struct panel *panel;
	cairo_surface_t *icon;
	int focused, pressed;
	char *path;
	char *displayname;
	struct wl_list link;
	struct custom_env env;
	char * const *argp;
	char * const *envp;
};

struct panel_clock {
	struct widget *widget;
	struct panel *panel;
	struct toytimer timer;
	char *format_string;
	time_t refresh_timer;
};

enum panel_network_state {
	PANEL_NETWORK_OFFLINE,
	PANEL_NETWORK_LINK,
	PANEL_NETWORK_ONLINE,
};

struct panel_network {
	struct widget *widget;
	struct panel *panel;
	struct toytimer timer;
	enum panel_network_state state;
	char ifname[IFNAMSIZ];
	char addr[INET_ADDRSTRLEN];
	char tooltip[128];
};

struct unlock_dialog {
	struct window *window;
	struct widget *widget;
	struct widget *button;
	int button_focused;
	int closing;
	struct desktop *desktop;
};

static void
panel_add_launchers(struct panel *panel, struct desktop *desktop);

#define XV6_DESKTOP_CHILD_MAX 64

struct xv6_desktop_child {
	pid_t pid;
	char name[96];
	char path[PATH_MAX];
};

static struct xv6_desktop_child xv6_desktop_children[XV6_DESKTOP_CHILD_MAX];

static void
xv6_desktop_note_child(pid_t pid, const char *name, const char *path)
{
	struct xv6_desktop_child *slot = NULL;

	if (pid <= 0)
		return;

	for (int i = 0; i < XV6_DESKTOP_CHILD_MAX; i++) {
		if (xv6_desktop_children[i].pid == pid) {
			slot = &xv6_desktop_children[i];
			break;
		}
		if (!slot && xv6_desktop_children[i].pid == 0)
			slot = &xv6_desktop_children[i];
	}
	if (!slot)
		slot = &xv6_desktop_children[0];

	slot->pid = pid;
	snprintf(slot->name, sizeof(slot->name), "%s", name ? name : "");
	snprintf(slot->path, sizeof(slot->path), "%s", path ? path : "");
}

static struct xv6_desktop_child *
xv6_desktop_find_child(pid_t pid)
{
	for (int i = 0; i < XV6_DESKTOP_CHILD_MAX; i++) {
		if (xv6_desktop_children[i].pid == pid)
			return &xv6_desktop_children[i];
	}
	return NULL;
}

static void
xv6_desktop_log_child_exit(pid_t pid, int status)
{
	struct xv6_desktop_child *child = xv6_desktop_find_child(pid);
	const char *name = child ? child->name : "";
	const char *path = child ? child->path : "";

	if (WIFEXITED(status)) {
		fprintf(stderr, "child %d exited status=%d name='%s' path='%s'\n",
			pid, WEXITSTATUS(status), name, path);
	} else if (WIFSIGNALED(status)) {
		fprintf(stderr, "child %d killed signal=%d name='%s' path='%s'\n",
			pid, WTERMSIG(status), name, path);
	} else {
		fprintf(stderr, "child %d changed status=0x%x name='%s' path='%s'\n",
			pid, status, name, path);
	}

	if (child)
		child->pid = 0;
}

static void
sigchild_handler(int s)
{
	int status;
	pid_t pid;

	while (pid = waitpid(-1, &status, WNOHANG), pid > 0)
		xv6_desktop_log_child_exit(pid, status);
}

static int
is_desktop_painted(struct desktop *desktop)
{
	struct output *output;

	wl_list_for_each(output, &desktop->outputs, link) {
		if (output->panel && !output->panel->painted)
			return 0;
		if (output->background && !output->background->painted)
			return 0;
	}

	return 1;
}

static void
check_desktop_ready(struct window *window)
{
	struct display *display;
	struct desktop *desktop;

	display = window_get_display(window);
	desktop = display_get_user_data(display);

	if (!desktop->painted && is_desktop_painted(desktop)) {
		desktop->painted = 1;

		weston_desktop_shell_desktop_ready(desktop->shell);
	}
}

static void
panel_launcher_activate(struct panel_launcher *widget)
{
	pid_t pid;

	pid = fork();
	if (pid < 0) {
		fprintf(stderr, "fork failed: %s\n", strerror(errno));
		return;
	}

	if (pid) {
		xv6_desktop_note_child(pid, widget->displayname, widget->argp[0]);
		return;
	}

	if (setsid() == -1)
		exit(EXIT_FAILURE);

	if (execve(widget->argp[0], widget->argp, widget->envp) < 0) {
		fprintf(stderr, "execl '%s' failed: %s\n", widget->argp[0],
			strerror(errno));
		exit(1);
	}
}

static void
panel_launcher_redraw_handler(struct widget *widget, void *data)
{
	struct panel_launcher *launcher = data;
	struct rectangle allocation;
	cairo_t *cr;

	cr = widget_cairo_create(launcher->panel->widget);

	widget_get_allocation(widget, &allocation);
	allocation.x += allocation.width / 2 -
		cairo_image_surface_get_width(launcher->icon) / 2;
	if (allocation.width > allocation.height)
		allocation.x += allocation.width / 2 - allocation.height / 2;
	allocation.y += allocation.height / 2 -
		cairo_image_surface_get_height(launcher->icon) / 2;
	if (allocation.height > allocation.width)
		allocation.y += allocation.height / 2 - allocation.width / 2;
	if (launcher->pressed) {
		allocation.x++;
		allocation.y++;
	}

	cairo_set_source_surface(cr, launcher->icon,
				 allocation.x, allocation.y);
	cairo_paint(cr);

	if (launcher->focused) {
		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.4);
		cairo_mask_surface(cr, launcher->icon,
				   allocation.x, allocation.y);
	}

	cairo_destroy(cr);
}

static int
panel_launcher_motion_handler(struct widget *widget, struct input *input,
			      uint32_t time, float x, float y, void *data)
{
	struct panel_launcher *launcher = data;

	widget_set_tooltip(widget, launcher->displayname, x, y);

	return CURSOR_LEFT_PTR;
}

static void
set_hex_color(cairo_t *cr, uint32_t color)
{
	cairo_set_source_rgba(cr,
			      ((color >> 16) & 0xff) / 255.0,
			      ((color >>  8) & 0xff) / 255.0,
			      ((color >>  0) & 0xff) / 255.0,
			      ((color >> 24) & 0xff) / 255.0);
}

static void
xv6_draw_gradient_logo(cairo_t *cr, double x, double y, double w, double h)
{
	cairo_pattern_t *pat;
	cairo_text_extents_t extents;
	const double tile = 6.0;

	cairo_save(cr);
	rounded_rect(cr, x, y, x + w, y + h, 5);
	cairo_clip(cr);

	pat = cairo_pattern_create_linear(x, y, x + w, y + h);
	cairo_pattern_add_color_stop_rgb(pat, 0.0, 0.02, 0.07, 0.33);
	cairo_pattern_add_color_stop_rgb(pat, 0.42, 0.02, 0.34, 0.36);
	cairo_pattern_add_color_stop_rgb(pat, 0.70, 0.46, 0.42, 0.28);
	cairo_pattern_add_color_stop_rgb(pat, 1.0, 0.68, 0.04, 0.42);
	cairo_set_source(cr, pat);
	cairo_paint(cr);
	cairo_pattern_destroy(pat);

	for (double yy = y; yy < y + h; yy += tile) {
		for (double xx = x; xx < x + w; xx += tile) {
			int cell = ((int)((xx - x) / tile) + (int)((yy - y) / tile)) & 1;

			cairo_set_source_rgba(cr, cell ? 1.0 : 0.0,
					      cell ? 1.0 : 0.0,
					      cell ? 1.0 : 0.0,
					      cell ? 0.055 : 0.13);
			cairo_rectangle(cr, xx, yy, tile, tile);
			cairo_fill(cr);
		}
	}

	cairo_restore(cr);

	cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.22);
	rounded_rect(cr, x + 0.5, y + 0.5, x + w - 0.5, y + h - 0.5, 5);
	cairo_stroke(cr);

	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 11.5);
	cairo_text_extents(cr, "xv6", &extents);
	cairo_move_to(cr,
		      x + (w - extents.width) / 2.0 - extents.x_bearing,
		      y + (h - extents.height) / 2.0 - extents.y_bearing);
	cairo_set_source_rgba(cr, 0, 0, 0, 0.48);
	cairo_text_path(cr, "xv6");
	cairo_set_line_width(cr, 2.0);
	cairo_stroke_preserve(cr);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
	cairo_fill(cr);
}

static void
panel_draw_logo(struct panel *panel, cairo_t *cr, const struct rectangle *allocation)
{
	double logo_w, size, x, y;
	bool horizontal =
		panel->panel_position == WESTON_DESKTOP_SHELL_PANEL_POSITION_TOP ||
		panel->panel_position == WESTON_DESKTOP_SHELL_PANEL_POSITION_BOTTOM;

	if (allocation->width <= XV6_PANEL_LOGO_PAD * 2 ||
	    allocation->height <= XV6_PANEL_LOGO_PAD * 2)
		return;

	size = horizontal ? allocation->height : allocation->width;
	size -= XV6_PANEL_LOGO_PAD * 2;
	if (size < 12)
		return;

	logo_w = horizontal ? size * 1.28 : size;
	x = horizontal ? allocation->x + XV6_PANEL_LOGO_PAD :
		allocation->x + (allocation->width - logo_w) / 2.0;
	y = horizontal ? allocation->y + (allocation->height - size) / 2.0 :
		allocation->y + XV6_PANEL_LOGO_PAD;

	xv6_draw_gradient_logo(cr, x, y, logo_w, size);
}

static struct panel_task *
desktop_find_task(struct desktop *desktop, uint32_t id)
{
	struct panel_task *task;

	wl_list_for_each(task, &desktop->task_list, link) {
		if (task->id == id)
			return task;
	}

	return NULL;
}

static void
desktop_schedule_panels(struct desktop *desktop)
{
	struct output *output;

	wl_list_for_each(output, &desktop->outputs, link) {
		if (output->panel)
			widget_schedule_redraw(output->panel->widget);
	}
}

static int
panel_task_count(struct desktop *desktop)
{
	struct panel_task *task;
	int count = 0;

	wl_list_for_each(task, &desktop->task_list, link)
		count++;

	return count;
}

static int
panel_task_width(struct panel *panel, int count)
{
	int width;

	if (count <= 0 || panel->task_width <= 0)
		return 0;

	width = panel->task_width / count;
	if (width > 150)
		width = 150;
	if (width < 72)
		width = 72;

	return width;
}

static struct panel_task *
panel_task_at(struct panel *panel, float x, float y)
{
	struct panel_task *task;
	int count = panel_task_count(panel->desktop);
	int width = panel_task_width(panel, count);
	int index;
	int i = 0;

	if (width <= 0)
		return NULL;
	if (x < panel->task_x || y < panel->task_y ||
	    y >= panel->task_y + panel->task_height)
		return NULL;

	index = (x - panel->task_x) / width;
	wl_list_for_each(task, &panel->desktop->task_list, link) {
		if (i == index && x < panel->task_x + (i + 1) * width)
			return task;
		i++;
	}

	return NULL;
}

static void
panel_draw_tasks(struct panel *panel, cairo_t *cr)
{
	struct panel_task *task;
	int count = panel_task_count(panel->desktop);
	int width = panel_task_width(panel, count);
	int x = panel->task_x;

	if (width <= 0)
		return;

	cairo_save(cr);
	cairo_rectangle(cr, panel->task_x, panel->task_y,
			panel->task_width, panel->task_height);
	cairo_clip(cr);
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 12);

	wl_list_for_each(task, &panel->desktop->task_list, link) {
		int text_x = x + 10;
		int text_y = panel->task_y + panel->task_height / 2 + 4;
		bool hovered = panel->has_hovered_task &&
			panel->hovered_task_id == task->id;

		if (x >= panel->task_x + panel->task_width)
			break;

		if (task->active)
			cairo_set_source_rgba(cr, 0.26, 0.47, 0.64, 0.95);
		else if (hovered)
			cairo_set_source_rgba(cr, 0.24, 0.28, 0.33, 0.94);
		else
			cairo_set_source_rgba(cr, 0.16, 0.19, 0.22, 0.88);
		cairo_rectangle(cr, x + 3, panel->task_y + 4,
				width - 6, panel->task_height - 8);
		cairo_fill(cr);

		if (hovered) {
			cairo_set_source_rgba(cr, 1.0, 1.0, 1.0,
					      task->active ? 0.42 : 0.28);
			cairo_rectangle(cr, x + 3.5, panel->task_y + 4.5,
					width - 7, panel->task_height - 9);
			cairo_stroke(cr);
		}

		cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, task->active ? 1.0 : 0.82);
		cairo_rectangle(cr, x + 8, panel->task_y + 4,
				width - 16, panel->task_height - 8);
		cairo_clip(cr);
		cairo_move_to(cr, text_x, text_y);
		cairo_show_text(cr, task->title ? task->title : "Window");
		cairo_reset_clip(cr);
		cairo_rectangle(cr, panel->task_x, panel->task_y,
				panel->task_width, panel->task_height);
		cairo_clip(cr);

		x += width;
	}

	cairo_restore(cr);
}

static void
panel_redraw_handler(struct widget *widget, void *data)
{
	cairo_surface_t *surface;
	cairo_t *cr;
	struct panel *panel = data;
	struct rectangle allocation;

	cr = widget_cairo_create(panel->widget);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	set_hex_color(cr, panel->color);
	cairo_paint(cr);
	widget_get_allocation(widget, &allocation);
	panel_draw_logo(panel, cr, &allocation);
	panel_draw_tasks(panel, cr);

	cairo_destroy(cr);
	surface = window_get_surface(panel->window);
	cairo_surface_destroy(surface);
	panel->painted = 1;
	check_desktop_ready(panel->window);
}

static int
panel_launcher_enter_handler(struct widget *widget, struct input *input,
			     float x, float y, void *data)
{
	struct panel_launcher *launcher = data;

	launcher->focused = 1;
	widget_schedule_redraw(widget);

	return CURSOR_LEFT_PTR;
}

static void
panel_launcher_leave_handler(struct widget *widget,
			     struct input *input, void *data)
{
	struct panel_launcher *launcher = data;

	launcher->focused = 0;
	widget_destroy_tooltip(widget);
	widget_schedule_redraw(widget);
}

static void
panel_launcher_button_handler(struct widget *widget,
			      struct input *input, uint32_t time,
			      uint32_t button,
			      enum wl_pointer_button_state state, void *data)
{
	struct panel_launcher *launcher;

	launcher = widget_get_user_data(widget);
	widget_schedule_redraw(widget);
	if (state == WL_POINTER_BUTTON_STATE_RELEASED)
		panel_launcher_activate(launcher);

}

static void
panel_button_handler(struct widget *widget, struct input *input, uint32_t time,
		     uint32_t button, enum wl_pointer_button_state state,
		     void *data)
{
	struct panel *panel = data;
	struct panel_task *task;
	int32_t x, y;

	if (state != WL_POINTER_BUTTON_STATE_RELEASED)
		return;

	input_get_position(input, &x, &y);
	task = panel_task_at(panel, x, y);
	if (task)
		weston_desktop_shell_activate_task(panel->desktop->shell,
						  task->id);
}

static int
panel_motion_handler(struct widget *widget, struct input *input,
		     uint32_t time, float x, float y, void *data)
{
	struct panel *panel = data;
	struct panel_task *task = panel_task_at(panel, x, y);
	bool had_hover = panel->has_hovered_task;
	uint32_t old_id = panel->hovered_task_id;

	if (task) {
		panel->has_hovered_task = true;
		panel->hovered_task_id = task->id;
		widget_set_tooltip(widget, task->title, x, y);
	} else {
		panel->has_hovered_task = false;
		widget_destroy_tooltip(widget);
	}

	if (had_hover != panel->has_hovered_task ||
	    old_id != panel->hovered_task_id)
		widget_schedule_redraw(widget);

	return CURSOR_LEFT_PTR;
}

static void
panel_leave_handler(struct widget *widget, struct input *input, void *data)
{
	struct panel *panel = data;

	(void)input;
	if (panel->has_hovered_task) {
		panel->has_hovered_task = false;
		widget_schedule_redraw(widget);
	}
	widget_destroy_tooltip(widget);
}

static void
panel_network_update(struct panel_network *network)
{
	static const char *const names[] = { "en0", "en1", "eth0" };
	int fd;

	network->state = PANEL_NETWORK_OFFLINE;
	snprintf(network->ifname, sizeof(network->ifname), "%s", "");
	snprintf(network->addr, sizeof(network->addr), "%s", "");
	snprintf(network->tooltip, sizeof(network->tooltip),
		 "Network disconnected");

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return;

	for (size_t i = 0; i < ARRAY_LENGTH(names); i++) {
		struct ifreq ifr;
		short flags;

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", names[i]);
		if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0)
			continue;

		flags = ifr.ifr_flags;
		snprintf(network->ifname, sizeof(network->ifname), "%s", names[i]);
		if (!(flags & IFF_UP))
			continue;

		network->state = PANEL_NETWORK_LINK;
		if (flags & IFF_RUNNING) {
			memset(&ifr, 0, sizeof(ifr));
			snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s",
				 names[i]);
			if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
				struct sockaddr_in *sin =
					(struct sockaddr_in *)&ifr.ifr_addr;

				if (sin->sin_addr.s_addr != 0 &&
				    inet_ntop(AF_INET, &sin->sin_addr,
					      network->addr,
					      sizeof(network->addr))) {
					network->state = PANEL_NETWORK_ONLINE;
					snprintf(network->tooltip,
						 sizeof(network->tooltip),
						 "Network connected: %s %s",
						 network->ifname,
						 network->addr);
					break;
				}
			}
			snprintf(network->tooltip, sizeof(network->tooltip),
				 "Network link up: %s", network->ifname);
			break;
		}

		snprintf(network->tooltip, sizeof(network->tooltip),
			 "Network interface down: %s", network->ifname);
		break;
	}

	close(fd);
}

static int panel_network_timer_reset(struct panel_network *network);

static void
panel_network_func(struct toytimer *tt)
{
	struct panel_network *network =
		container_of(tt, struct panel_network, timer);

	panel_network_update(network);
	widget_schedule_redraw(network->widget);
	panel_network_timer_reset(network);
}

static int
panel_network_timer_reset(struct panel_network *network)
{
	struct itimerspec its;

	its.it_interval.tv_sec = 0;
	its.it_interval.tv_nsec = 0;
	its.it_value.tv_sec = 2;
	its.it_value.tv_nsec = 0;
	toytimer_arm(&network->timer, &its);
	return 0;
}

static void
panel_network_redraw_handler(struct widget *widget, void *data)
{
	struct panel_network *network = data;
	struct rectangle allocation;
	cairo_t *cr;
	double cx, cy;
	double r, g, b;

	panel_network_update(network);
	widget_get_allocation(widget, &allocation);
	if (allocation.width == 0 || allocation.height == 0)
		return;

	switch (network->state) {
	case PANEL_NETWORK_ONLINE:
		r = 0.30; g = 0.78; b = 0.48;
		break;
	case PANEL_NETWORK_LINK:
		r = 0.94; g = 0.68; b = 0.25;
		break;
	case PANEL_NETWORK_OFFLINE:
	default:
		r = 0.55; g = 0.60; b = 0.65;
		break;
	}

	cx = allocation.x + allocation.width / 2.0;
	cy = allocation.y + allocation.height / 2.0;
	cr = widget_cairo_create(network->panel->widget);

	cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
	cairo_arc(cr, cx, cy, 12.0, 0, 2 * M_PI);
	cairo_fill(cr);

	cairo_set_line_width(cr, 2.0);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_source_rgba(cr, r, g, b, 0.96);
	cairo_arc(cr, cx, cy + 5, 3.0, M_PI, 2 * M_PI);
	cairo_stroke(cr);
	cairo_arc(cr, cx, cy + 5, 8.0, 1.14 * M_PI, 1.86 * M_PI);
	cairo_stroke(cr);
	cairo_arc(cr, cx, cy + 5, 13.0, 1.22 * M_PI, 1.78 * M_PI);
	cairo_stroke(cr);
	cairo_arc(cr, cx, cy + 7, 1.6, 0, 2 * M_PI);
	cairo_fill(cr);

	if (network->state == PANEL_NETWORK_OFFLINE) {
		cairo_set_source_rgba(cr, 0.95, 0.30, 0.30, 0.96);
		cairo_move_to(cr, cx - 9, cy + 10);
		cairo_line_to(cr, cx + 9, cy - 10);
		cairo_stroke(cr);
	}

	cairo_destroy(cr);
}

static int
panel_network_motion_handler(struct widget *widget, struct input *input,
			     uint32_t time, float x, float y, void *data)
{
	struct panel_network *network = data;

	widget_set_tooltip(widget, network->tooltip, x, y);
	return CURSOR_LEFT_PTR;
}

static void
panel_network_leave_handler(struct widget *widget,
			    struct input *input, void *data)
{
	widget_destroy_tooltip(widget);
}

static void
panel_destroy_network(struct panel_network *network)
{
	widget_destroy(network->widget);
	toytimer_fini(&network->timer);
	free(network);
}

static void
panel_add_network(struct panel *panel)
{
	struct panel_network *network;

	network = xzalloc(sizeof *network);
	network->panel = panel;
	panel->network = network;
	panel_network_update(network);
	toytimer_init(&network->timer, CLOCK_MONOTONIC,
		      window_get_display(panel->window), panel_network_func);
	panel_network_timer_reset(network);

	network->widget = widget_add_widget(panel->widget, network);
	widget_set_redraw_handler(network->widget, panel_network_redraw_handler);
	widget_set_motion_handler(network->widget, panel_network_motion_handler);
	widget_set_leave_handler(network->widget, panel_network_leave_handler);
}

static void
panel_launcher_touch_down_handler(struct widget *widget, struct input *input,
				  uint32_t serial, uint32_t time, int32_t id,
				  float x, float y, void *data)
{
	struct panel_launcher *launcher;

	launcher = widget_get_user_data(widget);
	launcher->focused = 1;
	widget_schedule_redraw(widget);
}

static void
panel_launcher_touch_up_handler(struct widget *widget, struct input *input,
				uint32_t serial, uint32_t time, int32_t id,
				void *data)
{
	struct panel_launcher *launcher;

	launcher = widget_get_user_data(widget);
	launcher->focused = 0;
	widget_schedule_redraw(widget);
	panel_launcher_activate(launcher);
}

static void
panel_launcher_tablet_tool_proximity_in_handler(struct widget *widget,
						struct tablet_tool *tool,
						struct tablet *tablet, void *data)
{
	struct panel_launcher *launcher;

	launcher = widget_get_user_data(widget);
	launcher->focused = 1;
	widget_schedule_redraw(widget);
}

static void
panel_launcher_tablet_tool_proximity_out_handler(struct widget *widget,
						 struct tablet_tool *tool, void *data)
{
	struct panel_launcher *launcher;

	launcher = widget_get_user_data(widget);
	launcher->focused = 0;
	widget_schedule_redraw(widget);
}

static void
panel_launcher_tablet_tool_up_handler(struct widget *widget,
				      struct tablet_tool *tool,
				      void *data)
{
	struct panel_launcher *launcher;

	launcher = widget_get_user_data(widget);
	panel_launcher_activate(launcher);
}

static void
panel_launcher_tablet_tool_button_handler(struct widget *widget,
					  struct tablet_tool *tool,
					  uint32_t button,
					  uint32_t state_w,
					  void *data)
{
	struct panel_launcher *launcher;
	enum zwp_tablet_tool_v2_button_state state = state_w;

	launcher = widget_get_user_data(widget);

	if (state == ZWP_TABLET_TOOL_V2_BUTTON_STATE_RELEASED)
		panel_launcher_activate(launcher);
}

static int clock_timer_reset(struct panel_clock *clock);

static void
clock_func(struct toytimer *tt)
{
	struct panel_clock *clock = container_of(tt, struct panel_clock, timer);

	widget_schedule_redraw(clock->widget);

	clock_timer_reset(clock);
}

static void
panel_clock_redraw_handler(struct widget *widget, void *data)
{
	struct panel_clock *clock = data;
	cairo_t *cr;
	struct rectangle allocation;
	cairo_text_extents_t extents;
	time_t rawtime;
	struct tm * timeinfo;
	char string[128];

	time(&rawtime);
	timeinfo = localtime(&rawtime);
	strftime(string, sizeof string, clock->format_string, timeinfo);

	widget_get_allocation(widget, &allocation);
	if (allocation.width == 0)
		return;

	cr = widget_cairo_create(clock->panel->widget);
	cairo_set_font_size(cr, 14);
	cairo_text_extents(cr, string, &extents);
	if (allocation.x > 0)
		allocation.x +=
			allocation.width - DEFAULT_SPACING * 1.5 - extents.width;
	else
		allocation.x +=
			allocation.width / 2 - extents.width / 2;
	allocation.y += allocation.height / 2 - 1 + extents.height / 2;
	cairo_move_to(cr, allocation.x + 1, allocation.y + 1);
	cairo_set_source_rgba(cr, 0, 0, 0, 0.85);
	cairo_show_text(cr, string);
	cairo_move_to(cr, allocation.x, allocation.y);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.85);
	cairo_show_text(cr, string);
	cairo_destroy(cr);
}

static int
clock_timer_reset(struct panel_clock *clock)
{
	struct itimerspec its;
	struct timespec ts;
	struct tm *tm;

	clock_gettime(CLOCK_REALTIME, &ts);
	tm = localtime(&ts.tv_sec);

	its.it_interval.tv_sec = 0;
	its.it_interval.tv_nsec = 0;
	its.it_value.tv_sec = clock->refresh_timer - tm->tm_sec % clock->refresh_timer;
	its.it_value.tv_nsec = 10000000; /* 10 ms late to ensure the clock digit has actually changed */
	timespec_add_nsec(&its.it_value, &its.it_value, -ts.tv_nsec);

	toytimer_arm(&clock->timer, &its);
	return 0;
}

static void
panel_destroy_clock(struct panel_clock *clock)
{
	widget_destroy(clock->widget);
	toytimer_fini(&clock->timer);
	free(clock);
}

static void
panel_add_clock(struct panel *panel)
{
	struct panel_clock *clock;

	clock = xzalloc(sizeof *clock);
	clock->panel = panel;
	panel->clock = clock;

	switch (panel->clock_format) {
	case CLOCK_FORMAT_MINUTES:
		clock->format_string = "%a %b %d, %I:%M %p";
		clock->refresh_timer = 60;
		break;
	case CLOCK_FORMAT_SECONDS:
		clock->format_string = "%a %b %d, %I:%M:%S %p";
		clock->refresh_timer = 1;
		break;
	case CLOCK_FORMAT_MINUTES_24H:
		clock->format_string = "%a %b %d, %H:%M";
		clock->refresh_timer = 60;
		break;
	case CLOCK_FORMAT_SECONDS_24H:
		clock->format_string = "%a %b %d, %H:%M:%S";
		clock->refresh_timer = 1;
		break;
	case CLOCK_FORMAT_NONE:
		assert(!"not reached");
	}

	toytimer_init(&clock->timer, CLOCK_MONOTONIC,
		      window_get_display(panel->window), clock_func);
	clock_timer_reset(clock);

	clock->widget = widget_add_widget(panel->widget, clock);
	widget_set_redraw_handler(clock->widget, panel_clock_redraw_handler);
}

static void
panel_resize_handler(struct widget *widget,
		     int32_t width, int32_t height, void *data)
{
	struct panel_launcher *launcher;
	struct panel *panel = data;
	int x = 0;
	int y = 0;
	int w = height > width ? width : height;
	int h = w;
	int clock_w;
	int network_w = 36;
	int horizontal = panel->panel_position == WESTON_DESKTOP_SHELL_PANEL_POSITION_TOP || panel->panel_position == WESTON_DESKTOP_SHELL_PANEL_POSITION_BOTTOM;
	int first_pad_h = horizontal ? 0 : DEFAULT_SPACING / 2;
	int first_pad_w = horizontal ? DEFAULT_SPACING / 2 : 0;
	int logo_advance = horizontal ? w + DEFAULT_SPACING / 2 : h + DEFAULT_SPACING / 2;

	if (horizontal)
		x += logo_advance;
	else
		y += logo_advance;

	wl_list_for_each(launcher, &panel->launcher_list, link) {
		widget_set_allocation(launcher->widget, x, y,
				      w + first_pad_w + 1, h + first_pad_h + 1);
		if (horizontal)
			x += w + first_pad_w;
		else
			y += h + first_pad_h;
		first_pad_h = first_pad_w = 0;
	}

	panel->task_x = x + (horizontal ? DEFAULT_SPACING / 2 : 0);
	panel->task_y = y + (horizontal ? 0 : DEFAULT_SPACING / 2);
	panel->task_width = 0;
	panel->task_height = 0;

	if (panel->clock_format == CLOCK_FORMAT_SECONDS)
		clock_w = 170;
	else /* CLOCK_FORMAT_MINUTES and 24H versions */
		clock_w = 150;

	if (horizontal) {
		x = width;
		if (panel->clock)
			x -= clock_w;
		if (panel->network)
			x -= network_w;
	} else {
		y = height;
		h = DEFAULT_SPACING * 3;
		if (panel->clock)
			y -= h;
		if (panel->network)
			y -= h;
	}

	if (horizontal) {
		panel->task_width = x - panel->task_x - DEFAULT_SPACING / 2;
		panel->task_height = height;
	} else {
		panel->task_width = width;
		panel->task_height = y - panel->task_y - DEFAULT_SPACING / 2;
	}
	if (panel->task_width < 0)
		panel->task_width = 0;
	if (panel->task_height < 0)
		panel->task_height = 0;

	if (horizontal) {
		int status_x = width;

		if (panel->network) {
			status_x -= network_w;
			widget_set_allocation(panel->network->widget,
					      status_x, y, network_w + 1, h + 1);
		}
		if (panel->clock) {
			status_x -= clock_w;
			widget_set_allocation(panel->clock->widget,
					      status_x, y, clock_w + 1, h + 1);
		}
	} else {
		int status_y = height;

		if (panel->network) {
			status_y -= h;
			widget_set_allocation(panel->network->widget,
					      x, status_y, w + 1, h + 1);
		}
		if (panel->clock) {
			status_y -= h;
			widget_set_allocation(panel->clock->widget,
					      x, status_y, w + 1, h + 1);
		}
	}
}

static void
panel_destroy(struct panel *panel);

static void
panel_configure(void *data,
		struct weston_desktop_shell *desktop_shell,
		uint32_t edges, struct window *window,
		int32_t width, int32_t height)
{
	struct desktop *desktop = data;
	struct surface *surface = window_get_user_data(window);
	struct panel *panel = container_of(surface, struct panel, base);
	struct output *owner;

	if (width < 1 || height < 1) {
		/* Shell plugin configures 0x0 for redundant panel. */
		owner = panel->owner;
		panel_destroy(panel);
		owner->panel = NULL;
		return;
	}

	switch (desktop->panel_position) {
	case WESTON_DESKTOP_SHELL_PANEL_POSITION_TOP:
	case WESTON_DESKTOP_SHELL_PANEL_POSITION_BOTTOM:
		height = 32;
		break;
	case WESTON_DESKTOP_SHELL_PANEL_POSITION_LEFT:
	case WESTON_DESKTOP_SHELL_PANEL_POSITION_RIGHT:
		switch (desktop->clock_format) {
		case CLOCK_FORMAT_NONE:
			width = 32;
			break;
		case CLOCK_FORMAT_MINUTES:
		case CLOCK_FORMAT_MINUTES_24H:
		case CLOCK_FORMAT_SECONDS_24H:
			width = 150;
			break;
		case CLOCK_FORMAT_SECONDS:
			width = 170;
			break;
		}
		break;
	}
	window_schedule_resize(panel->window, width, height);
}

static void
panel_destroy_launcher(struct panel_launcher *launcher)
{
	custom_env_fini(&launcher->env);

	free(launcher->path);
	free(launcher->displayname);

	cairo_surface_destroy(launcher->icon);

	widget_destroy(launcher->widget);
	wl_list_remove(&launcher->link);

	free(launcher);
}

static void
panel_destroy(struct panel *panel)
{
	struct panel_launcher *tmp;
	struct panel_launcher *launcher;

	if (panel->clock)
		panel_destroy_clock(panel->clock);
	if (panel->network)
		panel_destroy_network(panel->network);

	wl_list_for_each_safe(launcher, tmp, &panel->launcher_list, link)
		panel_destroy_launcher(launcher);

	widget_destroy(panel->widget);
	window_destroy(panel->window);

	free(panel);
}

static struct panel *
panel_create(struct desktop *desktop, struct output *output)
{
	struct panel *panel;
	struct weston_config_section *s;

	panel = xzalloc(sizeof *panel);

	panel->owner = output;
	panel->desktop = desktop;
	panel->base.configure = panel_configure;
	panel->window = window_create_custom(desktop->display);
	panel->widget = window_add_widget(panel->window, panel);
	wl_list_init(&panel->launcher_list);

	window_set_title(panel->window, "panel");
	window_set_user_data(panel->window, panel);

	widget_set_redraw_handler(panel->widget, panel_redraw_handler);
	widget_set_resize_handler(panel->widget, panel_resize_handler);
	widget_set_button_handler(panel->widget, panel_button_handler);
	widget_set_motion_handler(panel->widget, panel_motion_handler);
	widget_set_leave_handler(panel->widget, panel_leave_handler);

	panel->panel_position = desktop->panel_position;
	panel->clock_format = desktop->clock_format;
	panel_add_network(panel);
	if (panel->clock_format != CLOCK_FORMAT_NONE)
		panel_add_clock(panel);

	s = weston_config_get_section(desktop->config, "shell", NULL, NULL);
	weston_config_section_get_color(s, "panel-color",
					&panel->color, 0xaa000000);

	panel_add_launchers(panel, desktop);

	return panel;
}

static cairo_surface_t *
load_icon_or_fallback(const char *icon)
{
	cairo_surface_t *surface;
	cairo_status_t status;
	cairo_t *cr;

	if (icon) {
		surface = cairo_image_surface_create_from_png(icon);
		status = cairo_surface_status(surface);
		if (status == CAIRO_STATUS_SUCCESS)
			return surface;

		cairo_surface_destroy(surface);
		fprintf(stderr, "WARNING loading icon from file '%s', error: '%s'; using fallback\n",
			icon, cairo_status_to_string(status));
	}

	surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
					     24, 24);
	cr = cairo_create(surface);

	cairo_set_source_rgba(cr, 0.12, 0.17, 0.20, 1);
	cairo_paint(cr);

	cairo_set_source_rgba(cr, 0.20, 0.43, 0.62, 1);
	cairo_rectangle(cr, 2, 3, 20, 16);
	cairo_fill(cr);

	cairo_set_source_rgba(cr, 0.93, 0.96, 0.97, 1);
	cairo_set_line_width(cr, 2);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, 6, 8);
	cairo_line_to(cr, 10, 12);
	cairo_line_to(cr, 6, 16);
	cairo_stroke(cr);
	cairo_rectangle(cr, 12, 15, 6, 2);
	cairo_fill(cr);

	cairo_destroy(cr);

	return surface;
}

static void
panel_add_launcher(struct panel *panel, const char *icon, const char *path, const char *displayname)
{
	struct panel_launcher *launcher;

	launcher = xzalloc(sizeof *launcher);
	launcher->icon = load_icon_or_fallback(icon);
	launcher->path = xstrdup(path);
	launcher->displayname = xstrdup(displayname);

	custom_env_init_from_environ(&launcher->env);
	custom_env_add_from_exec_string(&launcher->env, launcher->path);
	launcher->envp = custom_env_get_envp(&launcher->env);
	launcher->argp = custom_env_get_argp(&launcher->env);

	launcher->panel = panel;
	wl_list_insert(panel->launcher_list.prev, &launcher->link);

	launcher->widget = widget_add_widget(panel->widget, launcher);
	widget_set_enter_handler(launcher->widget,
				 panel_launcher_enter_handler);
	widget_set_leave_handler(launcher->widget,
				   panel_launcher_leave_handler);
	widget_set_button_handler(launcher->widget,
				    panel_launcher_button_handler);
	widget_set_touch_down_handler(launcher->widget,
				      panel_launcher_touch_down_handler);
	widget_set_touch_up_handler(launcher->widget,
				    panel_launcher_touch_up_handler);
	widget_set_tablet_tool_up_handler(launcher->widget,
				panel_launcher_tablet_tool_up_handler);
	widget_set_tablet_tool_proximity_handlers(launcher->widget,
				panel_launcher_tablet_tool_proximity_in_handler,
				panel_launcher_tablet_tool_proximity_out_handler);
	widget_set_tablet_tool_button_handler(launcher->widget,
				panel_launcher_tablet_tool_button_handler);
	widget_set_redraw_handler(launcher->widget,
				  panel_launcher_redraw_handler);
	widget_set_motion_handler(launcher->widget,
				  panel_launcher_motion_handler);
}

enum {
	BACKGROUND_SCALE,
	BACKGROUND_SCALE_CROP,
	BACKGROUND_SCALE_FIT,
	BACKGROUND_TILE,
	BACKGROUND_CENTERED
};

static void
buffer_release(void *data, struct wl_buffer *buffer)
{
	wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buffer_listener = {
	buffer_release
};

static const char *
xv6_desktop_base_name(const char *path)
{
	const char *slash = path ? strrchr(path, '/') : NULL;

	return slash ? slash + 1 : (path ? path : "");
}

static bool
xv6_desktop_has_suffix(const char *name, const char *suffix)
{
	size_t ln, ls;

	if (!name || !suffix)
		return false;
	ln = strlen(name);
	ls = strlen(suffix);
	return ln >= ls && strcmp(name + ln - ls, suffix) == 0;
}

static bool
xv6_desktop_has_any_suffix(const char *name, const char *const *suffixes,
			   size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (xv6_desktop_has_suffix(name, suffixes[i]))
			return true;
	}
	return false;
}

static bool
xv6_desktop_contains_ci(const char *text, const char *needle)
{
	size_t nt;
	size_t nn;

	if (!text || !needle)
		return false;
	nt = strlen(text);
	nn = strlen(needle);
	if (nn == 0 || nt < nn)
		return false;
	for (size_t i = 0; i + nn <= nt; i++) {
		size_t j;

		for (j = 0; j < nn; j++) {
			if (tolower((unsigned char)text[i + j]) !=
			    tolower((unsigned char)needle[j]))
				break;
		}
		if (j == nn)
			return true;
	}
	return false;
}

static void
xv6_desktop_copy_text(char *dst, size_t dst_sz, const char *src)
{
	size_t i = 0;

	if (!dst_sz)
		return;
	if (!src)
		src = "";
	while (i + 1 < dst_sz && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static void
xv6_desktop_trim_line(char *s)
{
	size_t n;

	if (!s)
		return;
	while (*s == ' ' || *s == '\t')
		memmove(s, s + 1, strlen(s));
	n = strlen(s);
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
			 s[n - 1] == ' ' || s[n - 1] == '\t'))
		s[--n] = '\0';
}

static void
xv6_desktop_path_join(char *out, size_t out_sz, const char *dir,
		      const char *name)
{
	if (!dir || strcmp(dir, "/") == 0)
		snprintf(out, out_sz, "/%s", name ? name : "");
	else
		snprintf(out, out_sz, "%s/%s", dir, name ? name : "");
}

static void
xv6_desktop_strip_suffix(char *name)
{
	size_t n = strlen(name);

	if (n > 8 && strcmp(name + n - 8, ".desktop") == 0)
		name[n - 8] = '\0';
}

static uint32_t
xv6_desktop_parse_color(const char *s, uint32_t fallback)
{
	unsigned long v;
	char *end = NULL;

	if (!s || !*s)
		return fallback;
	v = strtoul(s, &end, 0);
	return end && end != s ? (uint32_t)v : fallback;
}

static bool
xv6_desktop_icon_is_file_like(enum desktop_icon_kind kind)
{
	return kind == DESKTOP_ICON_FILE ||
	       kind == DESKTOP_ICON_TEXT ||
	       kind == DESKTOP_ICON_IMAGE ||
	       kind == DESKTOP_ICON_ARCHIVE ||
	       kind == DESKTOP_ICON_MEDIA;
}

static enum desktop_icon_kind
xv6_desktop_file_kind_from_name(const char *name)
{
	static const char *const text_suffixes[] = {
		".txt", ".log", ".md", ".c", ".h", ".sh", ".ini", ".conf"
	};
	static const char *const image_suffixes[] = {
		".png", ".jpg", ".jpeg", ".gif", ".bmp", ".ppm", ".svg", ".ico"
	};
	static const char *const archive_suffixes[] = {
		".zip", ".tar", ".tgz", ".gz", ".bz2", ".xz", ".7z"
	};
	static const char *const media_suffixes[] = {
		".mp4", ".webm", ".mkv", ".mov", ".mp3", ".wav", ".ogg"
	};

	if (xv6_desktop_has_suffix(name, ".html") ||
	    xv6_desktop_has_suffix(name, ".htm"))
		return DESKTOP_ICON_BROWSER;
	if (xv6_desktop_has_any_suffix(name, text_suffixes,
				       ARRAY_LENGTH(text_suffixes)))
		return DESKTOP_ICON_TEXT;
	if (xv6_desktop_has_any_suffix(name, image_suffixes,
				       ARRAY_LENGTH(image_suffixes)))
		return DESKTOP_ICON_IMAGE;
	if (xv6_desktop_has_any_suffix(name, archive_suffixes,
				       ARRAY_LENGTH(archive_suffixes)))
		return DESKTOP_ICON_ARCHIVE;
	if (xv6_desktop_has_any_suffix(name, media_suffixes,
				       ARRAY_LENGTH(media_suffixes)))
		return DESKTOP_ICON_MEDIA;
	return DESKTOP_ICON_FILE;
}

static void
xv6_desktop_infer_icon_kind(struct desktop_icon *icon)
{
	const char *name = icon->name;
	const char *target = icon->target_path[0] ? icon->target_path :
		(icon->exec_path[0] ? icon->exec_path : icon->path);

	if (icon->kind == DESKTOP_ICON_DIR)
		return;

	if (icon->kind == DESKTOP_ICON_FILE) {
		icon->kind = xv6_desktop_file_kind_from_name(name);
		return;
	}

	if (xv6_desktop_contains_ci(name, "terminal") ||
	    xv6_desktop_contains_ci(target, "terminal"))
		icon->kind = DESKTOP_ICON_TERMINAL;
	else if (xv6_desktop_contains_ci(name, "files") ||
		 xv6_desktop_contains_ci(name, "proc") ||
		 xv6_desktop_contains_ci(name, "config") ||
		 xv6_desktop_contains_ci(target, "filemgr") ||
		 xv6_desktop_contains_ci(target, "xv6-open-files"))
		icon->kind = DESKTOP_ICON_FILEMGR;
	else if (xv6_desktop_contains_ci(name, "python") ||
		 xv6_desktop_contains_ci(name, "idle") ||
		 xv6_desktop_contains_ci(target, "python") ||
		 xv6_desktop_contains_ci(target, "idle"))
		icon->kind = DESKTOP_ICON_PYTHON;
	else if (xv6_desktop_contains_ci(name, "editor") ||
		 xv6_desktop_contains_ci(target, "vim"))
		icon->kind = DESKTOP_ICON_EDITOR;
	else if (xv6_desktop_contains_ci(name, "settings") ||
		 xv6_desktop_contains_ci(target, "xv6-settings"))
		icon->kind = DESKTOP_ICON_SETTINGS;
	else if (xv6_desktop_contains_ci(name, "browser") ||
		 xv6_desktop_contains_ci(name, "webkit") ||
		 xv6_desktop_contains_ci(target, "netsurf") ||
		 xv6_desktop_contains_ci(target, "webkit") ||
		 xv6_desktop_contains_ci(target, "chrom"))
		icon->kind = DESKTOP_ICON_BROWSER;
	else if (xv6_desktop_contains_ci(name, "game") ||
		 xv6_desktop_contains_ci(target, "peanutgb"))
		icon->kind = DESKTOP_ICON_GAME;
	else if (xv6_desktop_contains_ci(name, "gtk") ||
		 xv6_desktop_contains_ci(target, "gtk"))
		icon->kind = DESKTOP_ICON_GTK;
	else if (xv6_desktop_contains_ci(name, "x11") ||
		 xv6_desktop_contains_ci(target, "x11"))
		icon->kind = DESKTOP_ICON_X11;
	else if (xv6_desktop_contains_ci(name, "3d") ||
		 xv6_desktop_contains_ci(name, "gl") ||
		 xv6_desktop_contains_ci(name, "egl") ||
		 xv6_desktop_contains_ci(target, "gl") ||
		 xv6_desktop_contains_ci(target, "egl"))
		icon->kind = DESKTOP_ICON_GL;
}

static int
xv6_desktop_parse_exec_line(const char *exec_cmd, char *exec_path,
			    size_t exec_path_sz, char *exec_arg,
			    size_t exec_arg_sz)
{
	char tmp[320];
	char *s;
	char *arg;

	xv6_desktop_copy_text(tmp, sizeof(tmp), exec_cmd);
	xv6_desktop_trim_line(tmp);
	s = tmp;
	while (*s == ' ' || *s == '\t')
		s++;
	if (!*s)
		return -1;
	arg = s;
	while (*arg && *arg != ' ' && *arg != '\t')
		arg++;
	if (*arg) {
		*arg++ = '\0';
		while (*arg == ' ' || *arg == '\t')
			arg++;
	}
	xv6_desktop_copy_text(exec_path, exec_path_sz, s);
	xv6_desktop_copy_text(exec_arg, exec_arg_sz, arg);
	return exec_path[0] ? 0 : -1;
}

static void
xv6_desktop_load_shortcut(struct desktop_icon *icon)
{
	FILE *fp = fopen(icon->path, "r");
	char line[320];
	char exec_cmd[256] = "";
	char arg_cmd[256] = "";

	icon->kind = DESKTOP_ICON_SHORTCUT;
	xv6_desktop_strip_suffix(icon->name);
	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		char *s = line;

		while (*s == ' ' || *s == '\t')
			s++;
		if (strncmp(s, "Name=", 5) == 0) {
			xv6_desktop_copy_text(icon->name, sizeof(icon->name), s + 5);
			xv6_desktop_trim_line(icon->name);
		} else if (strncmp(s, "Exec=", 5) == 0) {
			xv6_desktop_copy_text(exec_cmd, sizeof(exec_cmd), s + 5);
			xv6_desktop_trim_line(exec_cmd);
		} else if (strncmp(s, "Arg=", 4) == 0) {
			xv6_desktop_copy_text(arg_cmd, sizeof(arg_cmd), s + 4);
			xv6_desktop_trim_line(arg_cmd);
		} else if (strncmp(s, "IconChar=", 9) == 0) {
			char ch[16];

			xv6_desktop_copy_text(ch, sizeof(ch), s + 9);
			xv6_desktop_trim_line(ch);
			icon->icon_char = ch[0];
		} else if (strncmp(s, "IconColor=", 10) == 0) {
			char color[32];

			xv6_desktop_copy_text(color, sizeof(color), s + 10);
			xv6_desktop_trim_line(color);
			icon->icon_color = xv6_desktop_parse_color(color, icon->icon_color);
		}
	}
	fclose(fp);
	if (exec_cmd[0]) {
		xv6_desktop_parse_exec_line(exec_cmd, icon->exec_path,
					    sizeof(icon->exec_path),
					    icon->exec_arg,
					    sizeof(icon->exec_arg));
		if (!icon->exec_arg[0] && arg_cmd[0])
			xv6_desktop_copy_text(icon->exec_arg,
					      sizeof(icon->exec_arg), arg_cmd);
	}
}

static int
xv6_desktop_icon_cmp(const void *a, const void *b)
{
	const struct desktop_icon *ia = a;
	const struct desktop_icon *ib = b;

	return strcmp(ia->name, ib->name);
}

static void
xv6_desktop_load_icons(struct background *background)
{
	DIR *dir;
	struct dirent *de;

	background->icon_count = 0;
	background->selected_icon = -1;
	background->hovered_icon = -1;
	background->last_click_icon = -1;
	dir = opendir(XV6_DESKTOP_DIR);
	if (!dir) {
		fprintf(stderr, "weston-desktop-shell: cannot open %s: %s\n",
			XV6_DESKTOP_DIR, strerror(errno));
		return;
	}

	while ((de = readdir(dir)) &&
	       background->icon_count < XV6_DESKTOP_ICON_MAX) {
		struct desktop_icon *icon;
		struct stat st;

		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;

		icon = &background->icons[background->icon_count];
		memset(icon, 0, sizeof(*icon));
		xv6_desktop_copy_text(icon->name, sizeof(icon->name), de->d_name);
		xv6_desktop_path_join(icon->path, sizeof(icon->path),
				      XV6_DESKTOP_DIR, de->d_name);
		if (!realpath(icon->path, icon->target_path))
			xv6_desktop_copy_text(icon->target_path,
					      sizeof(icon->target_path),
					      icon->path);
		if (stat(icon->path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			icon->kind = DESKTOP_ICON_DIR;
		} else if (xv6_desktop_has_suffix(icon->name, ".desktop")) {
			xv6_desktop_load_shortcut(icon);
		} else if (st.st_mode & 0111) {
			icon->kind = DESKTOP_ICON_EXEC;
			xv6_desktop_copy_text(icon->exec_path,
					      sizeof(icon->exec_path),
					      icon->path);
		} else {
			icon->kind = DESKTOP_ICON_FILE;
		}
		xv6_desktop_infer_icon_kind(icon);
		background->icon_count++;
	}
	closedir(dir);
	qsort(background->icons, background->icon_count,
	      sizeof(background->icons[0]), xv6_desktop_icon_cmp);
	fprintf(stderr, "weston-desktop-shell: loaded %d desktop entries from %s\n",
		background->icon_count, XV6_DESKTOP_DIR);
}

static void
xv6_desktop_layout_icons(struct background *background,
			 const struct rectangle *allocation)
{
	int cols;

	cols = (allocation->width - XV6_DESKTOP_ICON_PAD_X * 2) /
	       XV6_DESKTOP_ICON_STEP_X;
	if (cols < 1)
		cols = 1;

	for (int i = 0; i < background->icon_count; i++) {
		int col = i % cols;
		int row = i / cols;

		background->icons[i].x = allocation->x +
			XV6_DESKTOP_ICON_PAD_X + col * XV6_DESKTOP_ICON_STEP_X;
		background->icons[i].y = allocation->y +
			XV6_DESKTOP_ICON_PAD_Y + row * XV6_DESKTOP_ICON_STEP_Y;
		background->icons[i].w = XV6_DESKTOP_ICON_W;
		background->icons[i].h = XV6_DESKTOP_ICON_H;
	}
}

static void
xv6_desktop_draw_label(cairo_t *cr, const char *name, double cx, double y)
{
	char line[16];
	int len = 0;
	int row = 0;

	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(cr, 13.0);

	for (const char *s = name; *s && row < 2; s++) {
		if (len == 11 || *s == ' ') {
			cairo_text_extents_t extents;

			line[len] = '\0';
			cairo_text_extents(cr, line, &extents);
			cairo_move_to(cr, cx - extents.width / 2.0,
				      y + row * 16.0);
			cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
			cairo_text_path(cr, line);
			cairo_set_line_width(cr, 2.0);
			cairo_stroke_preserve(cr);
			cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
			cairo_fill(cr);
			row++;
			len = 0;
			if (*s == ' ')
				continue;
		}
		if (len < (int)sizeof(line) - 1)
			line[len++] = *s;
	}

	if (row < 2 && len > 0) {
		cairo_text_extents_t extents;

		line[len] = '\0';
		cairo_text_extents(cr, line, &extents);
		cairo_move_to(cr, cx - extents.width / 2.0, y + row * 16.0);
		cairo_set_source_rgba(cr, 0, 0, 0, 0.65);
		cairo_text_path(cr, line);
		cairo_set_line_width(cr, 2.0);
		cairo_stroke_preserve(cr);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
		cairo_fill(cr);
	}
}

static uint32_t
xv6_desktop_icon_default_color(enum desktop_icon_kind kind)
{
	switch (kind) {
	case DESKTOP_ICON_DIR:
	case DESKTOP_ICON_FILEMGR:
		return 0xffd5a34c;
	case DESKTOP_ICON_TERMINAL:
		return 0xff263449;
	case DESKTOP_ICON_BROWSER:
		return 0xff3d6e9e;
	case DESKTOP_ICON_PYTHON:
		return 0xff4b72b8;
	case DESKTOP_ICON_EDITOR:
	case DESKTOP_ICON_TEXT:
		return 0xffa65c3d;
	case DESKTOP_ICON_GAME:
		return 0xff6a5cad;
	case DESKTOP_ICON_GL:
		return 0xff3d8a6e;
	case DESKTOP_ICON_X11:
		return 0xff2d3644;
	case DESKTOP_ICON_GTK:
		return 0xff6ea63d;
	case DESKTOP_ICON_SETTINGS:
		return 0xff5f7f95;
	case DESKTOP_ICON_SHORTCUT:
		return 0xff5cb4d9;
	case DESKTOP_ICON_IMAGE:
		return 0xff46a27c;
	case DESKTOP_ICON_ARCHIVE:
		return 0xffa9783a;
	case DESKTOP_ICON_MEDIA:
		return 0xff7a5cad;
	case DESKTOP_ICON_EXEC:
		return 0xff6ea63d;
	case DESKTOP_ICON_FILE:
	default:
		return 0xffe9eef2;
	}
}

static void
xv6_desktop_draw_center_text(cairo_t *cr, const char *text,
			     double cx, double baseline, double size)
{
	cairo_text_extents_t extents;

	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, size);
	cairo_text_extents(cr, text, &extents);
	cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
	cairo_move_to(cr, cx - extents.width / 2.0, baseline);
	cairo_show_text(cr, text);
}

static void
xv6_desktop_draw_file_sheet(cairo_t *cr, double x, double y,
			    double w, double h)
{
	cairo_set_source_rgba(cr, 1, 1, 1, 0.90);
	cairo_rectangle(cr, x, y, w - 6, h);
	cairo_rectangle(cr, x + w - 6, y + 6, 6, h - 6);
	cairo_fill(cr);
	cairo_set_source_rgba(cr, 0.72, 0.78, 0.84, 1.0);
	cairo_move_to(cr, x + w - 6, y);
	cairo_line_to(cr, x + w, y + 6);
	cairo_line_to(cr, x + w - 6, y + 6);
	cairo_close_path(cr);
	cairo_fill(cr);
}

static void
xv6_desktop_draw_icon_body(cairo_t *cr, const struct desktop_icon *icon,
			   double x, double y)
{
	uint32_t color = icon->icon_color;
	double r, g, b;

	if (!color)
		color = xv6_desktop_icon_default_color(icon->kind);

	r = ((color >> 16) & 0xff) / 255.0;
	g = ((color >> 8) & 0xff) / 255.0;
	b = (color & 0xff) / 255.0;

	cairo_save(cr);
	cairo_translate(cr, x, y);
	cairo_set_source_rgba(cr, 0.12, 0.16, 0.18, 0.80);
	rounded_rect(cr, 0, 8, 48, 48, 5);
	cairo_fill(cr);

	if (icon->kind == DESKTOP_ICON_DIR) {
		cairo_set_source_rgba(cr, 0.91, 0.77, 0.43, 1.0);
		rounded_rect(cr, 5, 1, 25, 12, 3);
		cairo_fill(cr);
	}

	cairo_set_source_rgba(cr, r, g, b, 1.0);
	rounded_rect(cr, 4, 10, 40, 36, 4);
	cairo_fill(cr);

	if (icon->icon_char) {
		char label[2] = { icon->icon_char, 0 };

		xv6_desktop_draw_center_text(cr, label, 24, 39, 24.0);
		cairo_restore(cr);
		return;
	}

	switch (icon->kind) {
	case DESKTOP_ICON_TERMINAL:
	case DESKTOP_ICON_EXEC:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
		cairo_set_line_width(cr, 3.0);
		cairo_move_to(cr, 14, 23);
		cairo_line_to(cr, 20, 28);
		cairo_line_to(cr, 14, 33);
		cairo_stroke(cr);
		cairo_rectangle(cr, 24, 34, 10, 3);
		cairo_fill(cr);
		break;
	case DESKTOP_ICON_FILEMGR:
	case DESKTOP_ICON_DIR:
		cairo_set_source_rgba(cr, 1, 0.92, 0.62, 0.98);
		rounded_rect(cr, 10, 18, 25, 25, 3);
		cairo_fill(cr);
		rounded_rect(cr, 8, 24, 40, 40, 4);
		cairo_fill(cr);
		cairo_set_source_rgba(cr, 0.72, 0.45, 0.18, 0.35);
		cairo_rectangle(cr, 12, 29, 28, 2);
		cairo_fill(cr);
		break;
	case DESKTOP_ICON_BROWSER:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
		cairo_set_line_width(cr, 2.0);
		cairo_arc(cr, 24, 28, 13, 0, 2 * M_PI);
		cairo_stroke(cr);
		cairo_move_to(cr, 11, 28);
		cairo_line_to(cr, 37, 28);
		cairo_move_to(cr, 24, 15);
		cairo_curve_to(cr, 17, 21, 17, 35, 24, 41);
		cairo_curve_to(cr, 31, 35, 31, 21, 24, 15);
		cairo_stroke(cr);
		break;
	case DESKTOP_ICON_PYTHON:
		xv6_desktop_draw_center_text(cr, "Py", 24, 36, 18.0);
		break;
	case DESKTOP_ICON_EDITOR:
	case DESKTOP_ICON_TEXT:
		xv6_desktop_draw_file_sheet(cr, 13, 16, 22, 26);
		cairo_set_source_rgba(cr, r * 0.65, g * 0.65, b * 0.65, 1.0);
		for (int i = 0; i < 4; i++) {
			cairo_rectangle(cr, 17, 23 + i * 4, 14, 1.5);
			cairo_fill(cr);
		}
		break;
	case DESKTOP_ICON_GAME:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
		rounded_rect(cr, 10, 23, 38, 38, 8);
		cairo_fill(cr);
		cairo_set_source_rgba(cr, r, g, b, 1.0);
		cairo_rectangle(cr, 16, 29, 10, 3);
		cairo_rectangle(cr, 19, 26, 3, 10);
		cairo_fill(cr);
		cairo_arc(cr, 31, 29, 2.5, 0, 2 * M_PI);
		cairo_arc(cr, 37, 34, 2.5, 0, 2 * M_PI);
		cairo_fill(cr);
		break;
	case DESKTOP_ICON_GL:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.90);
		cairo_set_line_width(cr, 2.0);
		cairo_move_to(cr, 24, 15);
		cairo_line_to(cr, 36, 22);
		cairo_line_to(cr, 36, 35);
		cairo_line_to(cr, 24, 42);
		cairo_line_to(cr, 12, 35);
		cairo_line_to(cr, 12, 22);
		cairo_close_path(cr);
		cairo_stroke(cr);
		cairo_move_to(cr, 24, 15);
		cairo_line_to(cr, 24, 29);
		cairo_line_to(cr, 36, 22);
		cairo_move_to(cr, 24, 29);
		cairo_line_to(cr, 12, 22);
		cairo_move_to(cr, 24, 29);
		cairo_line_to(cr, 24, 42);
		cairo_stroke(cr);
		break;
	case DESKTOP_ICON_X11:
		xv6_desktop_draw_center_text(cr, "X", 24, 38, 25.0);
		break;
	case DESKTOP_ICON_GTK:
		xv6_desktop_draw_center_text(cr, "G", 24, 38, 24.0);
		break;
	case DESKTOP_ICON_SETTINGS:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
		cairo_set_line_width(cr, 2.5);
		cairo_arc(cr, 24, 29, 9.5, 0, 2 * M_PI);
		cairo_stroke(cr);
		cairo_arc(cr, 24, 29, 3.5, 0, 2 * M_PI);
		cairo_fill(cr);
		for (int i = 0; i < 8; i++) {
			double a = i * M_PI / 4.0;
			double x0 = 24 + cos(a) * 13.0;
			double y0 = 29 + sin(a) * 13.0;
			double x1 = 24 + cos(a) * 17.0;
			double y1 = 29 + sin(a) * 17.0;

			cairo_move_to(cr, x0, y0);
			cairo_line_to(cr, x1, y1);
		}
		cairo_stroke(cr);
		break;
	case DESKTOP_ICON_SHORTCUT:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
		cairo_rectangle(cr, 30, 31, 10, 3);
		cairo_rectangle(cr, 37, 24, 3, 10);
		cairo_fill(cr);
		break;
	case DESKTOP_ICON_IMAGE:
		xv6_desktop_draw_file_sheet(cr, 13, 16, 22, 26);
		cairo_set_source_rgba(cr, 0.22, 0.54, 0.40, 1.0);
		cairo_move_to(cr, 17, 36);
		cairo_line_to(cr, 24, 27);
		cairo_line_to(cr, 31, 36);
		cairo_close_path(cr);
		cairo_fill(cr);
		cairo_set_source_rgba(cr, 0.95, 0.78, 0.24, 1.0);
		cairo_arc(cr, 20, 23, 2.5, 0, 2 * M_PI);
		cairo_fill(cr);
		break;
	case DESKTOP_ICON_ARCHIVE:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
		cairo_rectangle(cr, 16, 16, 16, 26);
		cairo_fill(cr);
		cairo_set_source_rgba(cr, r * 0.65, g * 0.65, b * 0.65, 1.0);
		for (int i = 0; i < 5; i++) {
			cairo_rectangle(cr, 22, 17 + i * 5, 4, 3);
			cairo_fill(cr);
		}
		break;
	case DESKTOP_ICON_MEDIA:
		cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
		cairo_move_to(cr, 18, 18);
		cairo_line_to(cr, 18, 39);
		cairo_line_to(cr, 34, 28.5);
		cairo_close_path(cr);
		cairo_fill(cr);
		break;
	case DESKTOP_ICON_FILE:
	default:
		xv6_desktop_draw_file_sheet(cr, 13, 16, 22, 26);
		break;
	}
	cairo_restore(cr);
}

static void
xv6_desktop_draw_icons(cairo_t *cr, struct background *background,
		       const struct rectangle *allocation)
{
	xv6_desktop_layout_icons(background, allocation);

	for (int i = 0; i < background->icon_count; i++) {
		struct desktop_icon *icon = &background->icons[i];
		double ix = icon->x + 16;
		double iy = icon->y + 3;

		if (i == background->selected_icon) {
			cairo_set_source_rgba(cr, 0.31, 0.62, 0.91, 0.38);
			rounded_rect(cr, icon->x - 6, icon->y - 8,
				     icon->x + XV6_DESKTOP_ICON_W + 6,
				     icon->y + XV6_DESKTOP_ICON_H + 4, 5);
			cairo_fill(cr);
		} else if (i == background->hovered_icon) {
			cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
			rounded_rect(cr, icon->x - 6, icon->y - 8,
				     icon->x + XV6_DESKTOP_ICON_W + 6,
				     icon->y + XV6_DESKTOP_ICON_H + 4, 5);
			cairo_fill(cr);
		}
		xv6_desktop_draw_icon_body(cr, icon, ix, iy);
		xv6_desktop_draw_label(cr, icon->name,
				       icon->x + XV6_DESKTOP_ICON_W / 2.0,
				       icon->y + 68.0);
	}

	if (background->icon_count == 0) {
		cairo_select_font_face(cr, "sans-serif",
				       CAIRO_FONT_SLANT_NORMAL,
				       CAIRO_FONT_WEIGHT_NORMAL);
		cairo_set_font_size(cr, 22.0);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
		cairo_move_to(cr, allocation->x + 32, allocation->y + 48);
		cairo_show_text(cr, XV6_DESKTOP_DIR);
		cairo_set_font_size(cr, 14.0);
		cairo_set_source_rgba(cr, 0.90, 0.94, 0.96, 0.90);
		cairo_move_to(cr, allocation->x + 34, allocation->y + 82);
		cairo_show_text(cr, "No desktop entries");
	}
}

static int
xv6_desktop_icon_at(struct background *background, int x, int y)
{
	for (int i = 0; i < background->icon_count; i++) {
		struct desktop_icon *icon = &background->icons[i];

		if (x >= icon->x && x < icon->x + icon->w &&
		    y >= icon->y && y < icon->y + icon->h)
			return i;
	}
	return -1;
}

static void
xv6_desktop_launch_icon(const struct desktop_icon *icon)
{
	const char *path = icon->exec_path[0] ? icon->exec_path : icon->path;
	const char *arg = icon->exec_arg[0] ? icon->exec_arg : NULL;
	bool use_shell = false;
	int status;
	pid_t pid;

	if (xv6_desktop_icon_is_file_like(icon->kind))
		return;
	if (icon->kind == DESKTOP_ICON_DIR) {
		path = "/bin/filemgr";
		arg = icon->path;
	} else {
		int fd = open(path, O_RDONLY);
		char magic[2] = { 0, 0 };

		if (fd >= 0) {
			if (read(fd, magic, sizeof(magic)) == (ssize_t)sizeof(magic) &&
			    magic[0] == '#' && magic[1] == '!')
				use_shell = true;
			close(fd);
		}
	}

	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		int logfd;

		setpgid(0, 0);
		logfd = open("/tmp/weston-desktop-shell-app.log",
			     O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (logfd >= 0) {
			dup2(logfd, 1);
			dup2(logfd, 2);
			close(logfd);
		}
		if (use_shell && arg)
			execl("/bin/sh", "sh", path, arg, NULL);
		else if (use_shell)
			execl("/bin/sh", "sh", path, NULL);
		else if (arg)
			execl(path, xv6_desktop_base_name(path), arg, NULL);
		else
			execl(path, xv6_desktop_base_name(path), NULL);
		fprintf(stderr, "weston-desktop-shell: launch '%s' failed: %s\n",
			path, strerror(errno));
		_exit(127);
	}
	xv6_desktop_note_child(pid, icon->name, path);
	if (waitpid(pid, &status, WNOHANG) == pid)
		xv6_desktop_log_child_exit(pid, status);
}

static int
background_enter_handler(struct widget *widget, struct input *input,
			 float x, float y, void *data)
{
	struct background *background = data;
	int hovered;

	(void)input;
	background->pointer_x = (int)x;
	background->pointer_y = (int)y;
	hovered = xv6_desktop_icon_at(background, background->pointer_x,
				      background->pointer_y);
	if (hovered != background->hovered_icon) {
		background->hovered_icon = hovered;
		widget_schedule_redraw(widget);
	}
	return CURSOR_LEFT_PTR;
}

static int
background_motion_handler(struct widget *widget, struct input *input,
			  uint32_t time, float x, float y, void *data)
{
	struct background *background = data;
	int hovered;

	(void)input;
	(void)time;
	background->pointer_x = (int)x;
	background->pointer_y = (int)y;
	hovered = xv6_desktop_icon_at(background, background->pointer_x,
				      background->pointer_y);
	if (hovered != background->hovered_icon) {
		background->hovered_icon = hovered;
		widget_schedule_redraw(widget);
	}
	return CURSOR_LEFT_PTR;
}

static void
background_leave_handler(struct widget *widget, struct input *input, void *data)
{
	struct background *background = data;

	(void)input;
	if (background->hovered_icon != -1) {
		background->hovered_icon = -1;
		widget_schedule_redraw(widget);
	}
}

static void
background_button_handler(struct widget *widget, struct input *input,
			  uint32_t time, uint32_t button,
			  enum wl_pointer_button_state state, void *data)
{
	struct background *background = data;
	int idx;

	(void)input;
	if (!background->desktop_icons_enabled || button != BTN_LEFT ||
	    state != WL_POINTER_BUTTON_STATE_RELEASED)
		return;

	idx = xv6_desktop_icon_at(background, background->pointer_x,
				  background->pointer_y);
	if (idx < 0)
		return;

	if (idx == background->selected_icon &&
	    idx == background->last_click_icon &&
	    time - background->last_click_time < 500)
		xv6_desktop_launch_icon(&background->icons[idx]);

	background->selected_icon = idx;
	background->last_click_icon = idx;
	background->last_click_time = time;
	widget_schedule_redraw(widget);
}

static void
background_draw(struct widget *widget, void *data)
{
	struct background *background = data;

	if (!background->desktop_icons_enabled &&
	    !background->image && background->color) {
		struct display *display = window_get_display(background->window);
		struct wp_single_pixel_buffer_manager_v1 *sp_manager;
		struct wl_surface *wl_surface;
		struct wl_buffer *wl_buffer;
		uint32_t r8, g8, b8;
		uint32_t r32, g32, b32;

		/* Single pixel buffer must use scale 1 */
		window_set_buffer_scale(background->window, 1);

		sp_manager = display_get_single_pixel_buffer_manager(display);
		assert(sp_manager);
		wl_surface = widget_get_wl_surface(background->widget);
		assert(wl_surface);

		r8 = (background->color >> 16) & 0xff;
		g8 = (background->color >>  8) & 0xff;
		b8 = (background->color >>  0) & 0xff;

		r32 = r8 << 24 | r8 << 16 | r8 << 8 | r8;
		g32 = g8 << 24 | g8 << 16 | g8 << 8 | g8;
		b32 = b8 << 24 | b8 << 16 | b8 << 8 | b8;

		wl_buffer =
			wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(sp_manager,
										 r32,
										 g32,
										 b32,
										 0xffffffff);
		assert(wl_buffer);

		wl_surface_attach(wl_surface, wl_buffer, 0, 0);
		wl_buffer_add_listener(wl_buffer, &buffer_listener, NULL);
		widget_surface_flush(widget);
	} else {
		cairo_surface_t *surface, *image;
		cairo_pattern_t *pattern;
		cairo_matrix_t matrix;
		cairo_t *cr;
		double im_w, im_h;
		double sx, sy, s;
		double tx, ty;
		struct rectangle allocation;

		surface = window_get_surface(background->window);

		cr = widget_cairo_create(background->widget);
		cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
		if (background->color == 0)
			cairo_set_source_rgba(cr, 0.0, 0.0, 0.2, 1.0);
		else
			set_hex_color(cr, background->color);
		cairo_paint(cr);

		widget_get_allocation(widget, &allocation);
		image = NULL;
		if (background->image)
			image = load_cairo_surface(background->image);
		else if (background->color == 0) {
			char *name = file_name_with_datadir("pattern.png");

			image = load_cairo_surface(name);
			free(name);
		}

			if (image && background->type != -1) {
			im_w = cairo_image_surface_get_width(image);
			im_h = cairo_image_surface_get_height(image);
			sx = im_w / allocation.width;
			sy = im_h / allocation.height;

			pattern = cairo_pattern_create_for_surface(image);

			switch (background->type) {
			case BACKGROUND_SCALE:
				cairo_matrix_init_scale(&matrix, sx, sy);
				cairo_pattern_set_matrix(pattern, &matrix);
				cairo_pattern_set_extend(pattern, CAIRO_EXTEND_PAD);
				break;
			case BACKGROUND_SCALE_CROP:
			case BACKGROUND_SCALE_FIT:
				if (background->type == BACKGROUND_SCALE_CROP)
					s = (sx < sy) ? sx : sy;
				else
					s = (sx > sy) ? sx : sy;
				/* align center */
				tx = (im_w - s * allocation.width) * 0.5;
				ty = (im_h - s * allocation.height) * 0.5;
				cairo_matrix_init_translate(&matrix, tx, ty);
				cairo_matrix_scale(&matrix, s, s);
				cairo_pattern_set_matrix(pattern, &matrix);
				cairo_pattern_set_extend(pattern, CAIRO_EXTEND_PAD);
				break;
			case BACKGROUND_TILE:
				cairo_pattern_set_extend(pattern, CAIRO_EXTEND_REPEAT);
				break;
			case BACKGROUND_CENTERED:
				s = (sx < sy) ? sx : sy;
				if (s < 1.0)
					s = 1.0;

				/* align center */
				tx = (im_w - s * allocation.width) * 0.5;
				ty = (im_h - s * allocation.height) * 0.5;

				cairo_matrix_init_translate(&matrix, tx, ty);
				cairo_matrix_scale(&matrix, s, s);
				cairo_pattern_set_matrix(pattern, &matrix);
				break;
			}

			cairo_set_source(cr, pattern);
			cairo_paint(cr);
			cairo_pattern_destroy(pattern);
			cairo_surface_destroy(image);
			}

			if (background->desktop_icons_enabled)
				xv6_desktop_draw_icons(cr, background,
						       &allocation);

			cairo_destroy(cr);
			cairo_surface_destroy(surface);
	}

	background->painted = 1;
	check_desktop_ready(background->window);
}

static void
background_destroy(struct background *background);

static void
background_configure(void *data,
		     struct weston_desktop_shell *desktop_shell,
		     uint32_t edges, struct window *window,
		     int32_t width, int32_t height)
{
	struct output *owner;
	struct background *background =
		(struct background *) window_get_user_data(window);

	if (width < 1 || height < 1) {
		/* Shell plugin configures 0x0 for redundant background. */
		owner = background->owner;
		background_destroy(background);
		owner->background = NULL;
		return;
	}

	if (!background->desktop_icons_enabled &&
	    !background->image && background->color) {
		widget_set_use_cairo(background->widget, 0);
		widget_set_viewport_destination(background->widget, width, height);
		width = 1;
		height = 1;
	}

	widget_schedule_resize(background->widget, width, height);
}

static void
unlock_dialog_redraw_handler(struct widget *widget, void *data)
{
	struct unlock_dialog *dialog = data;
	struct rectangle allocation;
	cairo_surface_t *surface;
	cairo_t *cr;
	cairo_pattern_t *pat;
	double cx, cy, r, f;

	cr = widget_cairo_create(widget);

	widget_get_allocation(dialog->widget, &allocation);
	cairo_rectangle(cr, allocation.x, allocation.y,
			allocation.width, allocation.height);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0.6);
	cairo_fill(cr);

	cairo_translate(cr, allocation.x, allocation.y);
	if (dialog->button_focused)
		f = 1.0;
	else
		f = 0.7;

	cx = allocation.width / 2.0;
	cy = allocation.height / 2.0;
	r = (cx < cy ? cx : cy) * 0.4;
	pat = cairo_pattern_create_radial(cx, cy, r * 0.7, cx, cy, r);
	cairo_pattern_add_color_stop_rgb(pat, 0.0, 0, 0.86 * f, 0);
	cairo_pattern_add_color_stop_rgb(pat, 0.85, 0.2 * f, f, 0.2 * f);
	cairo_pattern_add_color_stop_rgb(pat, 1.0, 0, 0.86 * f, 0);
	cairo_set_source(cr, pat);
	cairo_pattern_destroy(pat);
	cairo_arc(cr, cx, cy, r, 0.0, 2.0 * M_PI);
	cairo_fill(cr);

	widget_set_allocation(dialog->button,
			      allocation.x + cx - r,
			      allocation.y + cy - r, 2 * r, 2 * r);

	cairo_destroy(cr);

	surface = window_get_surface(dialog->window);
	cairo_surface_destroy(surface);
}

static void
unlock_dialog_button_handler(struct widget *widget,
			     struct input *input, uint32_t time,
			     uint32_t button,
			     enum wl_pointer_button_state state, void *data)
{
	struct unlock_dialog *dialog = data;
	struct desktop *desktop = dialog->desktop;

	if (button == BTN_LEFT) {
		if (state == WL_POINTER_BUTTON_STATE_RELEASED &&
		    !dialog->closing) {
			display_defer(desktop->display, &desktop->unlock_task);
			dialog->closing = 1;
		}
	}
}

static void
unlock_dialog_touch_down_handler(struct widget *widget, struct input *input,
		   uint32_t serial, uint32_t time, int32_t id,
		   float x, float y, void *data)
{
	struct unlock_dialog *dialog = data;

	dialog->button_focused = 1;
	widget_schedule_redraw(widget);
}

static void
unlock_dialog_touch_up_handler(struct widget *widget, struct input *input,
				uint32_t serial, uint32_t time, int32_t id,
				void *data)
{
	struct unlock_dialog *dialog = data;
	struct desktop *desktop = dialog->desktop;

	dialog->button_focused = 0;
	widget_schedule_redraw(widget);
	display_defer(desktop->display, &desktop->unlock_task);
	dialog->closing = 1;
}

static void
unlock_dialog_keyboard_focus_handler(struct window *window,
				     struct input *device, void *data)
{
	window_schedule_redraw(window);
}

static int
unlock_dialog_widget_enter_handler(struct widget *widget,
				   struct input *input,
				   float x, float y, void *data)
{
	struct unlock_dialog *dialog = data;

	dialog->button_focused = 1;
	widget_schedule_redraw(widget);

	return CURSOR_LEFT_PTR;
}

static void
unlock_dialog_widget_leave_handler(struct widget *widget,
				   struct input *input, void *data)
{
	struct unlock_dialog *dialog = data;

	dialog->button_focused = 0;
	widget_schedule_redraw(widget);
}

static struct unlock_dialog *
unlock_dialog_create(struct desktop *desktop)
{
	struct display *display = desktop->display;
	struct unlock_dialog *dialog;
	struct wl_surface *surface;

	dialog = xzalloc(sizeof *dialog);

	dialog->window = window_create_custom(display);
	dialog->widget = window_frame_create(dialog->window, dialog);
	window_set_title(dialog->window, "Unlock your desktop");

	window_set_user_data(dialog->window, dialog);
	window_set_keyboard_focus_handler(dialog->window,
					  unlock_dialog_keyboard_focus_handler);
	dialog->button = widget_add_widget(dialog->widget, dialog);
	widget_set_redraw_handler(dialog->widget,
				  unlock_dialog_redraw_handler);
	widget_set_enter_handler(dialog->button,
				 unlock_dialog_widget_enter_handler);
	widget_set_leave_handler(dialog->button,
				 unlock_dialog_widget_leave_handler);
	widget_set_button_handler(dialog->button,
				  unlock_dialog_button_handler);
	widget_set_touch_down_handler(dialog->button,
				      unlock_dialog_touch_down_handler);
	widget_set_touch_up_handler(dialog->button,
				      unlock_dialog_touch_up_handler);

	surface = window_get_wl_surface(dialog->window);
	weston_desktop_shell_set_lock_surface(desktop->shell, surface);

	window_schedule_resize(dialog->window, 260, 230);

	return dialog;
}

static void
unlock_dialog_destroy(struct unlock_dialog *dialog)
{
	window_destroy(dialog->window);
	free(dialog);
}

static void
unlock_dialog_finish(struct task *task, uint32_t events)
{
	struct desktop *desktop =
		container_of(task, struct desktop, unlock_task);

	weston_desktop_shell_unlock(desktop->shell);
	unlock_dialog_destroy(desktop->unlock_dialog);
	desktop->unlock_dialog = NULL;
}

static void
desktop_shell_configure(void *data,
			struct weston_desktop_shell *desktop_shell,
			uint32_t edges,
			struct wl_surface *surface,
			int32_t width, int32_t height)
{
	struct window *window = wl_surface_get_user_data(surface);
	struct surface *s = window_get_user_data(window);

	s->configure(data, desktop_shell, edges, window, width, height);
}

static void
desktop_shell_prepare_lock_surface(void *data,
				   struct weston_desktop_shell *desktop_shell)
{
	struct desktop *desktop = data;

	if (!desktop->locking) {
		weston_desktop_shell_unlock(desktop->shell);
		return;
	}

	if (!desktop->unlock_dialog) {
		desktop->unlock_dialog = unlock_dialog_create(desktop);
		desktop->unlock_dialog->desktop = desktop;
	}
}

static void
desktop_shell_grab_cursor(void *data,
			  struct weston_desktop_shell *desktop_shell,
			  uint32_t cursor)
{
	struct desktop *desktop = data;

	switch (cursor) {
	case WESTON_DESKTOP_SHELL_CURSOR_NONE:
		desktop->grab_cursor = CURSOR_BLANK;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_BUSY:
		desktop->grab_cursor = CURSOR_WATCH;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_MOVE:
		desktop->grab_cursor = CURSOR_DRAGGING;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_TOP:
		desktop->grab_cursor = CURSOR_TOP;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_BOTTOM:
		desktop->grab_cursor = CURSOR_BOTTOM;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_LEFT:
		desktop->grab_cursor = CURSOR_LEFT;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_RIGHT:
		desktop->grab_cursor = CURSOR_RIGHT;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_TOP_LEFT:
		desktop->grab_cursor = CURSOR_TOP_LEFT;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_TOP_RIGHT:
		desktop->grab_cursor = CURSOR_TOP_RIGHT;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_BOTTOM_LEFT:
		desktop->grab_cursor = CURSOR_BOTTOM_LEFT;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_BOTTOM_RIGHT:
		desktop->grab_cursor = CURSOR_BOTTOM_RIGHT;
		break;
	case WESTON_DESKTOP_SHELL_CURSOR_ARROW:
	default:
		desktop->grab_cursor = CURSOR_LEFT_PTR;
	}
}

static void
desktop_shell_task_added(void *data,
			 struct weston_desktop_shell *desktop_shell,
			 uint32_t id, const char *title)
{
	struct desktop *desktop = data;
	struct panel_task *task = desktop_find_task(desktop, id);

	if (!task) {
		task = xzalloc(sizeof *task);
		task->id = id;
		wl_list_insert(desktop->task_list.prev, &task->link);
	}

	free(task->title);
	task->title = xstrdup(title && title[0] ? title : "Window");
	desktop_schedule_panels(desktop);
}

static void
desktop_shell_task_removed(void *data,
			   struct weston_desktop_shell *desktop_shell,
			   uint32_t id)
{
	struct desktop *desktop = data;
	struct panel_task *task = desktop_find_task(desktop, id);

	if (!task)
		return;

	wl_list_remove(&task->link);
	free(task->title);
	free(task);
	desktop_schedule_panels(desktop);
}

static void
desktop_shell_task_activated(void *data,
			     struct weston_desktop_shell *desktop_shell,
			     uint32_t id)
{
	struct desktop *desktop = data;
	struct panel_task *task;

	wl_list_for_each(task, &desktop->task_list, link)
		task->active = task->id == id;

	desktop_schedule_panels(desktop);
}

static const struct weston_desktop_shell_listener listener = {
	desktop_shell_configure,
	desktop_shell_prepare_lock_surface,
	desktop_shell_grab_cursor,
	desktop_shell_task_added,
	desktop_shell_task_removed,
	desktop_shell_task_activated
};

static void
background_destroy(struct background *background)
{
	widget_destroy(background->widget);
	window_destroy(background->window);

	free(background->image);
	free(background);
}

static struct background *
background_create(struct desktop *desktop, struct output *output)
{
	struct background *background;
	struct weston_config_section *s;
	char *type;

	background = xzalloc(sizeof *background);
	background->owner = output;
	background->base.configure = background_configure;
	background->window = window_create_custom(desktop->display);
	background->widget = window_add_widget(background->window, background);
	window_set_user_data(background->window, background);
	widget_set_redraw_handler(background->widget, background_draw);
	widget_set_enter_handler(background->widget, background_enter_handler);
	widget_set_motion_handler(background->widget, background_motion_handler);
	widget_set_leave_handler(background->widget, background_leave_handler);
	widget_set_button_handler(background->widget, background_button_handler);
	widget_set_transparent(background->widget, 0);
	background->desktop_icons_enabled = true;
	background->selected_icon = -1;
	background->hovered_icon = -1;
	background->last_click_icon = -1;
	xv6_desktop_load_icons(background);

	s = weston_config_get_section(desktop->config, "shell", NULL, NULL);
	weston_config_section_get_string(s, "background-image",
					 &background->image, NULL);
	weston_config_section_get_color(s, "background-color",
					&background->color, 0x00000000);

	/* Backgrounds must be fully opaque. */
	if (background->color != 0)
		background->color |= 0xFF000000;

	weston_config_section_get_string(s, "background-type",
					 &type, "tile");
	if (type == NULL) {
		fprintf(stderr, "%s: out of memory\n", program_invocation_short_name);
		exit(EXIT_FAILURE);
	}

	if (strcmp(type, "scale") == 0) {
		background->type = BACKGROUND_SCALE;
	} else if (strcmp(type, "scale-crop") == 0) {
		background->type = BACKGROUND_SCALE_CROP;
	} else if (strcmp(type, "scale-fit") == 0) {
		background->type = BACKGROUND_SCALE_FIT;
	} else if (strcmp(type, "tile") == 0) {
		background->type = BACKGROUND_TILE;
	} else if (strcmp(type, "centered") == 0) {
		background->type = BACKGROUND_CENTERED;
	} else {
		background->type = -1;
		fprintf(stderr, "invalid background-type: %s\n",
			type);
	}

	free(type);

	return background;
}

static int
grab_surface_enter_handler(struct widget *widget, struct input *input,
			   float x, float y, void *data)
{
	struct desktop *desktop = data;

	return desktop->grab_cursor;
}

static void
grab_surface_destroy(struct desktop *desktop)
{
	widget_destroy(desktop->grab_widget);
	window_destroy(desktop->grab_window);
}

static void
grab_surface_create(struct desktop *desktop)
{
	struct wl_surface *s;

	desktop->grab_window = window_create_custom(desktop->display);
	window_set_user_data(desktop->grab_window, desktop);

	s = window_get_wl_surface(desktop->grab_window);
	weston_desktop_shell_set_grab_surface(desktop->shell, s);

	desktop->grab_widget =
		window_add_widget(desktop->grab_window, desktop);
	/* We set the allocation to 1x1 at 0,0 so the fake enter event
	 * at 0,0 will go to this widget. */
	widget_set_allocation(desktop->grab_widget, 0, 0, 1, 1);

	widget_set_enter_handler(desktop->grab_widget,
				 grab_surface_enter_handler);
}

static void
output_destroy(struct output *output)
{
	if (output->background)
		background_destroy(output->background);
	if (output->panel)
		panel_destroy(output->panel);
	wl_output_destroy(output->output);
	wl_list_remove(&output->link);

	free(output);
}

static void
desktop_destroy_outputs(struct desktop *desktop)
{
	struct output *tmp;
	struct output *output;

	wl_list_for_each_safe(output, tmp, &desktop->outputs, link)
		output_destroy(output);
}

static void
output_handle_geometry(void *data,
                       struct wl_output *wl_output,
                       int x, int y,
                       int physical_width,
                       int physical_height,
                       int subpixel,
                       const char *make,
                       const char *model,
                       int transform)
{
	struct output *output = data;

	output->x = x;
	output->y = y;

	if (output->panel)
		window_set_buffer_transform(output->panel->window, transform);
	if (output->background)
		window_set_buffer_transform(output->background->window, transform);
}

static void
output_handle_mode(void *data,
		   struct wl_output *wl_output,
		   uint32_t flags,
		   int width,
		   int height,
		   int refresh)
{
}

static void
output_handle_done(void *data,
                   struct wl_output *wl_output)
{
}

static void
output_handle_scale(void *data,
                    struct wl_output *wl_output,
                    int32_t scale)
{
	struct output *output = data;
	struct background *background = output->background;

	if (output->panel)
		window_set_buffer_scale(output->panel->window, scale);
	if (background && !background->color)
		window_set_buffer_scale(output->background->window, scale);
}

static const struct wl_output_listener output_listener = {
	output_handle_geometry,
	output_handle_mode,
	output_handle_done,
	output_handle_scale
};

static void
output_init(struct output *output, struct desktop *desktop)
{
	struct wl_surface *surface;

	if (desktop->want_panel) {
		output->panel = panel_create(desktop, output);
		surface = window_get_wl_surface(output->panel->window);
		weston_desktop_shell_set_panel(desktop->shell,
					       output->output, surface);
	}

	if (desktop->want_background) {
		output->background = background_create(desktop, output);
		surface = window_get_wl_surface(output->background->window);
		weston_desktop_shell_set_background(desktop->shell,
						    output->output, surface);
	}
}

static void
create_output(struct desktop *desktop, uint32_t id)
{
	struct output *output;

	output = zalloc(sizeof *output);
	if (!output)
		return;

	output->output =
		display_bind(desktop->display, id, &wl_output_interface, 2);
	output->server_output_id = id;

	wl_output_add_listener(output->output, &output_listener, output);

	wl_list_insert(&desktop->outputs, &output->link);

	/* On start up we may process an output global before the shell global
	 * in which case we can't create the panel and background just yet */
	if (desktop->shell)
		output_init(output, desktop);
}

static void
output_remove(struct desktop *desktop, struct output *output)
{
	struct output *cur;
	struct output *rep = NULL;

	if (!output->background) {
		output_destroy(output);
		return;
	}

	/* Find a wl_output that is a clone of the removed wl_output.
	 * We don't want to leave the clone without a background or panel. */
	wl_list_for_each(cur, &desktop->outputs, link) {
		if (cur == output)
			continue;

		/* XXX: Assumes size matches. */
		if (cur->x == output->x && cur->y == output->y) {
			rep = cur;
			break;
		}
	}

	if (rep) {
		/* If found and it does not already have a background or panel,
		 * hand over the background and panel so they don't get
		 * destroyed.
		 *
		 * We never create multiple backgrounds or panels for clones,
		 * but if the compositor moves outputs, a pair of wl_outputs
		 * might become "clones". This may happen temporarily when
		 * an output is about to be removed and the rest are reflowed.
		 * In this case it is correct to let the background/panel be
		 * destroyed.
		 */

		if (!rep->background) {
			rep->background = output->background;
			output->background = NULL;
			rep->background->owner = rep;
		}

		if (!rep->panel) {
			rep->panel = output->panel;
			output->panel = NULL;
			if (rep->panel)
				rep->panel->owner = rep;
		}
	}

	output_destroy(output);
}

static void
global_handler(struct display *display, uint32_t id,
	       const char *interface, uint32_t version, void *data)
{
	struct desktop *desktop = data;

	if (!strcmp(interface, "weston_desktop_shell")) {
		desktop->shell = display_bind(desktop->display,
					      id,
					      &weston_desktop_shell_interface,
					      1);
		weston_desktop_shell_add_listener(desktop->shell,
						  &listener,
						  desktop);
	} else if (!strcmp(interface, "wl_output")) {
		create_output(desktop, id);
	}
}

static void
global_handler_remove(struct display *display, uint32_t id,
	       const char *interface, uint32_t version, void *data)
{
	struct desktop *desktop = data;
	struct output *output;

	if (!strcmp(interface, "wl_output")) {
		wl_list_for_each(output, &desktop->outputs, link) {
			if (output->server_output_id == id) {
				output_remove(desktop, output);
				break;
			}
		}
	}
}

static void
panel_add_launchers(struct panel *panel, struct desktop *desktop)
{
	struct weston_config_section *s;
	char *icon, *path, *displayname;
	const char *name;
	int count;

	count = 0;
	s = NULL;
	while (weston_config_next_section(desktop->config, &s, &name)) {
		if (strcmp(name, "launcher") != 0)
			continue;

		weston_config_section_get_string(s, "icon", &icon, NULL);
		weston_config_section_get_string(s, "path", &path, NULL);
		weston_config_section_get_string(s, "displayname", &displayname, NULL);
		if (displayname == NULL)
			displayname = xstrdup(basename(path));

		if (icon != NULL && path != NULL) {
			panel_add_launcher(panel, icon, path, displayname);
			count++;
		} else {
			fprintf(stderr, "invalid launcher section\n");
		}

		free(icon);
		free(path);
		free(displayname);
	}

	if (count == 0) {
		/* add default launcher */
		panel_add_launcher(panel,
				   NULL,
				   BINDIR "/weston-terminal",
				   "Terminal");
	}
}

static void
parse_panel_position(struct desktop *desktop, struct weston_config_section *s)
{
	char *position;

	desktop->want_panel = 1;

	weston_config_section_get_string(s, "panel-position", &position, "top");
	if (strcmp(position, "top") == 0) {
		desktop->panel_position = WESTON_DESKTOP_SHELL_PANEL_POSITION_TOP;
	} else if (strcmp(position, "bottom") == 0) {
		desktop->panel_position = WESTON_DESKTOP_SHELL_PANEL_POSITION_BOTTOM;
	} else if (strcmp(position, "left") == 0) {
		desktop->panel_position = WESTON_DESKTOP_SHELL_PANEL_POSITION_LEFT;
	} else if (strcmp(position, "right") == 0) {
		desktop->panel_position = WESTON_DESKTOP_SHELL_PANEL_POSITION_RIGHT;
	} else {
		/* 'none' is valid here */
		if (strcmp(position, "none") != 0)
			fprintf(stderr, "Wrong panel position: %s\n", position);
		desktop->want_panel = 0;
	}
	free(position);
}

static void
parse_clock_format(struct desktop *desktop, struct weston_config_section *s)
{
	char *clock_format;

	weston_config_section_get_string(s, "clock-format", &clock_format, "");
	if (strcmp(clock_format, "minutes") == 0)
		desktop->clock_format = CLOCK_FORMAT_MINUTES;
	else if (strcmp(clock_format, "seconds") == 0)
		desktop->clock_format = CLOCK_FORMAT_SECONDS;
	else if (strcmp(clock_format, "minutes-24h") == 0)
		desktop->clock_format = CLOCK_FORMAT_MINUTES_24H;
	else if (strcmp(clock_format, "seconds-24h") == 0)
		desktop->clock_format = CLOCK_FORMAT_SECONDS_24H;
	else if (strcmp(clock_format, "none") == 0)
		desktop->clock_format = CLOCK_FORMAT_NONE;
	else
		desktop->clock_format = DEFAULT_CLOCK_FORMAT;
	free(clock_format);
}

int main(int argc, char *argv[])
{
	struct desktop desktop = { 0 };
	struct output *output;
	struct weston_config_section *s;
	const char *config_file;

	desktop.unlock_task.run = unlock_dialog_finish;
	wl_list_init(&desktop.outputs);
	wl_list_init(&desktop.task_list);

	config_file = weston_config_get_name_from_env();
	desktop.config = weston_config_parse(config_file);
	s = weston_config_get_section(desktop.config, "shell", NULL, NULL);
	weston_config_section_get_bool(s, "locking", &desktop.locking, true);
	weston_config_section_get_bool(s, "background-client",
				       &desktop.want_background, true);
	parse_panel_position(&desktop, s);
	parse_clock_format(&desktop, s);

	desktop.display = display_create(&argc, argv);
	if (desktop.display == NULL) {
		fprintf(stderr, "failed to create display: %s\n",
			strerror(errno));
		weston_config_destroy(desktop.config);
		return -1;
	}

	display_set_user_data(desktop.display, &desktop);
	display_set_global_handler(desktop.display, global_handler);
	display_set_global_handler_remove(desktop.display, global_handler_remove);

	/* Create panel and background for outputs processed before the shell
	 * global interface was processed */
	if (desktop.want_panel)
		weston_desktop_shell_set_panel_position(desktop.shell, desktop.panel_position);
	wl_list_for_each(output, &desktop.outputs, link)
		if (!output->background)
			output_init(output, &desktop);

	grab_surface_create(&desktop);

	signal(SIGCHLD, sigchild_handler);

	display_run(desktop.display);

	/* Cleanup */
	grab_surface_destroy(&desktop);
	desktop_destroy_outputs(&desktop);
	if (desktop.unlock_dialog)
		unlock_dialog_destroy(desktop.unlock_dialog);
	weston_desktop_shell_destroy(desktop.shell);
	display_destroy(desktop.display);
	weston_config_destroy(desktop.config);

	return 0;
}
