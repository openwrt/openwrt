// SPDX-License-Identifier: GPL-2.0-only
/*
 * ucgfiber-lcd: show the WAN download and upload rate on the front panel
 * display of the Ubiquiti UCG-Fiber, updated once per second.
 *
 * Usage: ucgfiber-lcd [device], default br-wan. The rates come from the
 * byte counters of that network device.
 *
 * The panel (160x80 pixels, RGB565) is a DRM device of the panel-mipi-dbi
 * driver, which has one connector, one CRTC and one mode. The program draws
 * into a dumb buffer with plain DRM ioctls. On any error it exits; procd
 * starts it again.
 */
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int fd;
static uint32_t fb_id;
static uint16_t *pixels;	/* the buffer, RGB565 */
static int width, height, stride;	/* stride in pixels */

/* print what failed, with the system's error text if err is not 0, and exit */
static void die(const char *what, int err)
{
	if (err)
		fprintf(stderr, "ucgfiber-lcd: %s: %s\n", what, strerror(err));
	else
		fprintf(stderr, "ucgfiber-lcd: %s\n", what);
	exit(1);
}

static void xioctl(unsigned long req, void *arg, const char *what)
{
	if (ioctl(fd, req, arg) < 0)
		die(what, errno);
}

/* Show a buffer of the panel's size on the first connector and CRTC. */
static void panel_open(const char *path)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector con = { 0 };
	struct drm_mode_modeinfo mode;
	struct drm_mode_create_dumb cd = { 0 };
	struct drm_mode_map_dumb md = { 0 };
	struct drm_mode_fb_cmd2 fb = { 0 };
	struct drm_mode_crtc crtc = { 0 };
	uint32_t crtc_id, conn_id;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		die(path, errno);

	/* the kernel copies at most the number of ids asked for */
	res.count_crtcs = 1;
	res.crtc_id_ptr = (uintptr_t)&crtc_id;
	res.count_connectors = 1;
	res.connector_id_ptr = (uintptr_t)&conn_id;
	xioctl(DRM_IOCTL_MODE_GETRESOURCES, &res, "GETRESOURCES");
	if (!res.count_crtcs || !res.count_connectors)
		die("no CRTC or connector", 0);

	/* a first call with no room for modes makes the kernel probe them */
	con.connector_id = conn_id;
	xioctl(DRM_IOCTL_MODE_GETCONNECTOR, &con, "GETCONNECTOR");
	if (con.count_modes != 1)
		die("not one mode", 0);
	con.count_props = 0;
	con.count_encoders = 0;
	con.modes_ptr = (uintptr_t)&mode;
	xioctl(DRM_IOCTL_MODE_GETCONNECTOR, &con, "GETCONNECTOR");
	/* the kernel copied the mode only if there is still just one */
	if (con.count_modes != 1)
		die("not one mode", 0);

	cd.width = mode.hdisplay;
	cd.height = mode.vdisplay;
	cd.bpp = 16;
	xioctl(DRM_IOCTL_MODE_CREATE_DUMB, &cd, "CREATE_DUMB");
	md.handle = cd.handle;
	xioctl(DRM_IOCTL_MODE_MAP_DUMB, &md, "MAP_DUMB");
	pixels = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		      md.offset);
	if (pixels == MAP_FAILED)
		die("mmap", errno);
	width = cd.width;
	height = cd.height;
	stride = cd.pitch / 2;
	if (width < 160 || height < 80)	/* the layout below needs this size */
		die("panel smaller than 160x80", 0);

	fb.width = cd.width;
	fb.height = cd.height;
	fb.pixel_format = DRM_FORMAT_RGB565;
	fb.handles[0] = cd.handle;
	fb.pitches[0] = cd.pitch;
	xioctl(DRM_IOCTL_MODE_ADDFB2, &fb, "ADDFB2");
	fb_id = fb.fb_id;

	crtc.crtc_id = crtc_id;
	crtc.fb_id = fb_id;
	crtc.set_connectors_ptr = (uintptr_t)&conn_id;
	crtc.count_connectors = 1;
	crtc.mode = mode;
	crtc.mode_valid = 1;
	xioctl(DRM_IOCTL_MODE_SETCRTC, &crtc, "SETCRTC");
}

/* Tell the driver the buffer changed; it then sends it to the panel. */
static void panel_flush(void)
{
	struct drm_mode_fb_dirty_cmd d = { .fb_id = fb_id };

	xioctl(DRM_IOCTL_MODE_DIRTYFB, &d, "DIRTYFB");
}

/*
 * Layout: upload in the top row, download in the bottom row. Each row has
 * the rate in Mbit/s with one decimal, right-aligned, an M, and a triangle
 * on the right: up for upload, down for download.
 *
 * All characters are drawn from the tables below, DIGIT_ROWS dots high, each
 * dot DOT_SIZE x DOT_SIZE pixels.
 */
#define DIGIT_ROWS	9	/* height of every character, in dots */
#define DIGIT_COLS	6	/* widths in dots */
#define UNIT_COLS	5	/* the M */
#define TRIANGLE_COLS	9

/* sizes and positions in pixels */
#define DOT_SIZE	2
#define DIGIT_WIDTH	(DIGIT_COLS * DOT_SIZE)
#define DIGIT_HEIGHT	(DIGIT_ROWS * DOT_SIZE)
#define UNIT_WIDTH	(UNIT_COLS * DOT_SIZE)
#define TRIANGLE_WIDTH	(TRIANGLE_COLS * DOT_SIZE)
#define POINT_SIZE	(2 * DOT_SIZE)	/* the decimal point, square */
#define CHAR_SPACE	3	/* between characters */
#define TRIANGLE_SPACE	6	/* between the M and the triangle */

/* the widest row, "9999.9M" and the triangle, centred on the 160 pixels */
#define ROW_WIDTH	(5 * DIGIT_WIDTH + POINT_SIZE + UNIT_WIDTH + \
			 6 * CHAR_SPACE + TRIANGLE_SPACE + TRIANGLE_WIDTH)
#define TRIANGLE_LEFT	((160 + ROW_WIDTH) / 2 - TRIANGLE_WIDTH)
#define UNIT_LEFT	(TRIANGLE_LEFT - TRIANGLE_SPACE - UNIT_WIDTH)

/* the rows keep clear of the window's rounded corners */
#define UPLOAD_TOP	13
#define DOWNLOAD_TOP	49

#define BLACK	0x0000
#define WHITE	0xffff
#define ORANGE	0xfd20
#define BLUE	0x041f

/*
 * The characters, drawn by hand like a segment display: '#' is a dot. Where
 * a table holds several characters side by side, one column apart, character
 * i starts at column (width + 1) * i.
 */
static const char *const digits[DIGIT_ROWS] = {
	/* 0     1      2      3      4      5      6      7      8      9 */
	"###### ....## ###### ###### ##..## ###### ###### ###### ###### ######",
	"##..## ....## ....## ....## ##..## ##.... ##.... ....## ##..## ##..##",
	"##..## ....## ....## ....## ##..## ##.... ##.... ....## ##..## ##..##",
	"##..## ....## ....## ....## ##..## ##.... ##.... ....## ##..## ##..##",
	"##..## ....## ###### ###### ###### ###### ###### ....## ###### ######",
	"##..## ....## ##.... ....## ....## ....## ##..## ....## ##..## ....##",
	"##..## ....## ##.... ....## ....## ....## ##..## ....## ##..## ....##",
	"##..## ....## ##.... ....## ....## ....## ##..## ....## ##..## ....##",
	"###### ....## ###### ###### ....## ###### ###### ....## ###### ######",
};

/* the M, smaller, on the digits' base line */
static const char *const letter_m[DIGIT_ROWS] = {
	".....",
	".....",
	"#...#",
	"##.##",
	"#.#.#",
	"#...#",
	"#...#",
	"#...#",
	"#...#",
};

static const char *const triangles[DIGIT_ROWS] = {
	/* up     down */
	"....#.... #########",
	"....#.... .#######.",
	"...###... .#######.",
	"...###... ..#####..",
	"..#####.. ..#####..",
	"..#####.. ...###...",
	".#######. ...###...",
	".#######. ....#....",
	"######### ....#....",
};

/* rectangle w pixels wide and h high, top-left corner at x, y */
static void fill(int x, int y, int w, int h, uint16_t color)
{
	int row, col;

	for (row = y; row < y + h; row++)
		for (col = x; col < x + w; col++)
			pixels[row * stride + col] = color;
}

/* the dot in row, col of a character whose top-left corner is at x, y */
static void draw_dot(int x, int y, int row, int col, uint16_t color)
{
	fill(x + col * DOT_SIZE, y + row * DOT_SIZE, DOT_SIZE, DOT_SIZE, color);
}

/* the character in columns first..first+ncols-1 of table, top-left at x, y */
static void draw_glyph(const char *const *table, int first, int ncols, int x,
		       int y, uint16_t color)
{
	int row, col;

	for (row = 0; row < DIGIT_ROWS; row++)
		for (col = 0; col < ncols; col++)
			if (table[row][first + col] == '#')
				draw_dot(x, y, row, col, color);
}

/* digit d (0-9), top-left corner at x, y */
static void draw_digit(int d, int x, int y)
{
	draw_glyph(digits, (DIGIT_COLS + 1) * d, DIGIT_COLS, x, y, WHITE);
}

/* the M of the row whose top is at y */
static void draw_unit(int y, uint16_t color)
{
	draw_glyph(letter_m, 0, UNIT_COLS, UNIT_LEFT, y, color);
}

/* the triangle of the row whose top is at y */
static void draw_triangle(int up, int y, uint16_t color)
{
	draw_glyph(triangles, up ? 0 : TRIANGLE_COLS + 1, TRIANGLE_COLS,
		   TRIANGLE_LEFT, y, color);
}

/* one row: n tenths of Mbit/s as 9999.9, then M and triangle in color */
static void draw_row(unsigned long n, int y, int up, uint16_t color)
{
	int x = UNIT_LEFT - CHAR_SPACE - DIGIT_WIDTH;

	/* the decimal, the point, then the whole Mbit/s from right to left */
	draw_digit(n % 10, x, y);
	x -= CHAR_SPACE + POINT_SIZE;
	fill(x, y + DIGIT_HEIGHT - POINT_SIZE, POINT_SIZE, POINT_SIZE,
	     WHITE);
	n /= 10;
	do {
		x -= CHAR_SPACE + DIGIT_WIDTH;
		draw_digit(n % 10, x, y);
		n /= 10;
	} while (n && x >= CHAR_SPACE + DIGIT_WIDTH);
	draw_unit(y, color);
	draw_triangle(up, y, color);
}

/* rates in tenths of Mbit/s */
static void draw_rates(unsigned long up, unsigned long down)
{
	fill(0, 0, width, height, BLACK);
	draw_row(up, UPLOAD_TOP, 1, ORANGE);
	draw_row(down, DOWNLOAD_TOP, 0, BLUE);
	panel_flush();
}

/* a byte counter of dev ("rx_bytes" or "tx_bytes"); -1 if unreadable */
static long long read_bytes(const char *dev, const char *name)
{
	char path[128];
	long long value;
	FILE *file;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s",
		 dev, name);
	file = fopen(path, "r");
	if (!file)
		return -1;
	if (fscanf(file, "%lld", &value) != 1)
		value = -1;
	fclose(file);
	return value;
}

/* tenths of Mbit/s from two counts 1 s apart, rounded; 0 if not known */
static unsigned long mbit10(long long prev, long long cur)
{
	if (prev < 0 || cur < prev)
		return 0;
	return ((cur - prev) * 8 + 50000) / 100000;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "br-wan";
	long long rx, tx, prev_rx, prev_tx;
	struct timespec next;

	panel_open("/dev/dri/card0");
	draw_rates(0, 0);
	prev_rx = read_bytes(dev, "rx_bytes");
	prev_tx = read_bytes(dev, "tx_bytes");
	clock_gettime(CLOCK_MONOTONIC, &next);
	for (;;) {
		/* wake at whole seconds from the start, so each step is 1 s */
		next.tv_sec++;
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
		rx = read_bytes(dev, "rx_bytes");
		tx = read_bytes(dev, "tx_bytes");
		/* on the WAN device, sent = upload, received = download */
		draw_rates(mbit10(prev_tx, tx), mbit10(prev_rx, rx));
		prev_rx = rx;
		prev_tx = tx;
	}
}
