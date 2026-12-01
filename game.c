/*
 * ASCII Doom-style maze raycaster (terminal)
 *
 * Build:  gcc -O3 -march=native -flto -o game game.c -lm -lpthread -ldl  (needs miniaudio.h next to game.c)
 * Run:    ./game [maze_file] [sound_file] or ./game --level 1..99
 *         Defaults to assets/mazel1.txt. After the menu you play a run of consecutive levels:
 *           HARD = 4, EXTREME = 6, IMPOSSIBLE = 7, INFINITE = 99 (procedural after 7).
 *         Levels 1-7 load assets/mazelN.txt; levels 8+ are randomly generated 88x88 mazes
 *         (connected, S + far D + edge E + W + 5 code digits). --level 37 forces a generated map.
 *         Assets live in "assets/".
 *
 * Maze file: '#' = wall, '.' = empty, 'S' = start,
 *            digits '0'-'9' = walls that are candidate spots for the color code.
 *            One of the digit cells is chosen at random; a black panel showing
 *            4 random color acronyms (R O Y G B Pi Pu Bl) is drawn on its faces.
 *            In the minimap, digits are shown as '#'.
 *
 * Controls (AZERTY):
 *   Z / S : forward / backward
 *   Q / D : strafe left / right
 *   K / L : turn camera left / right
 *   Shift : sprint (drains the stamina bar; locked until stamina > 25 once it hits 0)
 *   M     : toggle minimap
 *   E / Space : press the input rectangle under the crosshair (on the 'W' panel)
 *   Mouse click : press the rectangle you click on (needs a terminal with mouse reporting)
 *
 * 'W' = input panel (4 rectangles, start as '?'; each press cycles R O Y G B Pi Pu Bl).
 *       Match the code shown on the hidden panel -> outlines blink green and the exit opens.
 * 'E' = exit: looks like a normal wall until solved, then turns green. Walk into it to win.
 * 'D' = spawn point of the glitch entity. It patrols the maze; if you are within 9 cells OR in its straight
 *       line of sight (any distance) it chases you through the maze (it gives up after 6 s without either). Touch = the game closes.
 *       It is only drawn in the 3D view, never on the minimap.
 *       It also plays glitch.mp3 on endless repeat, louder the closer it is (silent at 8+ cells).
 *       If the sound file or an audio device is missing, the game just runs silently.
 * Music: after 30-50 s of silence a random music1.mp3 / music2.mp3 / music3.mp3 (in the folder you run the game from)
 *       plays once; when it ends there is another 30-50 s of silence, then another one (never the same track twice in a row).
 *       Missing files are skipped; with none at all there is simply no music. It fades out when the game ends.
 *   X     : quit (Ctrl+C also works)
 *
 * Hold-to-move: in terminals that support the kitty keyboard protocol (kitty,
 * WezTerm, Ghostty, foot, Alacritty, ...) real key press/release events are used:
 * no repeat delay, and you can hold Z and K (etc.) at the same time.
 * Other terminals fall back to OS key-repeat; MAZE_HOLD adjusts the fallback hold window (default 0.65 s).
 *
 * HUD: countdown timer (6:00 -> "YOU LOSE"), stamina bar, crosshair.
 *
 * Test hooks (optional env vars): MAZE_SEED=n, MAZE_TIME=seconds, MAZE_VIEW="x y angle_rad", MAZE_NOENT=1 (no entity), MAZE_NOSOUND=1 (mute), MAZE_MUSIC_GAP="min max" (seconds of silence between tracks),
 *                                 COLUMNS / LINES when not on a tty, MAZE_HOLD=seconds (legacy key-repeat hold time).
 *                                 MAZE_FPS=n (frame-rate cap, 10..240, default 60).
 *                                 MAZE_SYNC=0 (turn off synchronized output, which stops half-drawn frames on terminals that support it).
 */

#define _DEFAULT_SOURCE
#include <math.h>
#include <errno.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* audio: miniaudio (single header, public domain / MIT-0) decodes the mp3 and mixes it */
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MAX_W 256
#define MAX_H 256

typedef struct {
    char c;
    unsigned char fg, bg; /* 256-color index, 0 = terminal default */
    unsigned char tag;    /* 0 = not panel, 2 = panel, 1 = Bl letter (gets a white outline) */
    unsigned char slot;   /* 0 = none, 1..4 = clickable input rectangle */
} Cell;

static char maze[MAX_H][MAX_W + 1];
static int mapW = 0, mapH = 0;
static int g_max_levels = 4;   /* set by menu: HARD=4, EXTREME=6, IMPOSSIBLE/INFINITE=7 */

/* digit cells = possible code locations */
static int digX[MAX_W * MAX_H > 4096 ? 4096 : MAX_W * MAX_H];
static int digY[MAX_W * MAX_H > 4096 ? 4096 : MAX_W * MAX_H];
static int digN = 0;
static int codeX = -1, codeY = -1; /* chosen cell, -1 if none */
static int wX = -1, wY = -1;       /* 'W' input panel cell */
static int exitX = -1, exitY = -1; /* 'E' exit cell */
static int guess[4] = {-1, -1, -1, -1}; /* -1 = '?', else index into COLORS */
static int solved = 0;             /* code entered correctly -> exit open */
#define REACH_DIST 4.0             /* max distance to press a rectangle */
static int dX = -1, dY = -1;       /* 'D' entity spawn cell */

/* ---------- color code panel ---------- */

typedef struct {
    const char *label;   /* acronym */
    unsigned char fg;    /* letter color */
    unsigned char bg;    /* slot background */
} CodeColor;

/* R O Y G B Pi Pu Bl */
static const CodeColor COLORS[8] = {
    {"R",  196, 16},   /* red    */
    {"O",  208, 16},   /* orange */
    {"Y",  226, 16},   /* yellow */
    {"G",   46, 16},   /* green  */
    {"B",   27, 16},   /* blue   */
    {"Pi", 213, 16},   /* pink   */
    {"Pu", 129, 16},   /* purple */
    {"Bl", 240, 16},   /* black: dark gray letters, drawn with a white outline */
};

static int code[4];

#define TW 59
#define TH 11
#define PANEL_U0 0.04
#define PANEL_U1 0.96
#define PANEL_V0 0.30
#define PANEL_V1 0.70

static Cell tex[TH][TW];

/* 5x7 glyphs for the letters we need */
static const char *glyph(char ch) {
    switch (ch) {
        case 'R': return "####.#...##...#####.#.#..#..#.#...#";
        case 'O': return ".###.#...##...##...##...##...#.###.";
        case 'Y': return "#...##...#.#.#...#....#....#....#..";
        case 'G': return ".###.#...##....#.####...##...#.###.";
        case 'B': return "####.#...##...#####.#...##...#####.";
        case 'P': return "####.#...##...#####.#....#....#....";
        case 'u': return "..........#...##...##...##..##.##.#";
        case 'l': return ".##....#....#....#....#....#...###.";
        case 'i': return "..#........##....#....#....#...###.";
        case 'U': return "#...##...##...##...##...##...#.###.";
        case 'L': return "#....#....#....#....#....#....#####";
        case 'S': return ".#####....#.....###.....#....#####.";
        case 'E': return "######....#....####.#....#....#####";
        case '?': return ".###.""#...#""....#""...#.""..#..""......""..#..";
        case 'W': return "#...##...##...##.#.##.#.###.###...#";
        case 'I': return "#####..#....#....#....#....#..#####";
        case 'N': return "#...###..###..###.#.##..###..##...#";
        default:  return "...................................";
    }
}

static void build_texture(void) {
    for (int y = 0; y < TH; y++)
        for (int x = 0; x < TW; x++) {
            tex[y][x].c = ' ';
            tex[y][x].fg = 16;
            tex[y][x].bg = 16;
            tex[y][x].tag = 2;
        }
        for (int s = 0; s < 4; s++) {
            const CodeColor *cc = &COLORS[code[s]];
            int bx = 2 + s * 14; /* slot box start (13 wide) */
            for (int y = 1; y <= 9; y++)
                for (int x = 0; x < 13; x++) {
                    tex[y][bx + x].bg = cc->bg;
                    tex[y][bx + x].fg = cc->fg;
                }
                int n = (int)strlen(cc->label);
            int lx = bx + 1 + (n == 1 ? 3 : 0);
            for (int k = 0; k < n; k++) {
                const char *g = glyph(cc->label[k]);
                for (int gy = 0; gy < 7; gy++)
                    for (int gx = 0; gx < 5; gx++)
                        if (g[gy * 5 + gx] == '#') {
                            Cell *t = &tex[2 + gy][lx + k * 6 + gx];
                            t->c = '#';
                            if (code[s] == 7) t->tag = 1; /* Bl letter pixel */
                        }
            }
        }
}

/* input panel ('W'): 4 outlined rectangles, '?' until pressed, then a color acronym.
 * Once solved the outlines blink green. Rebuilt every frame (cheap). */
static Cell texW[TH][TW];

static void build_input_texture(double t) {
    int blink = ((int)(t * 3.0)) & 1;
    unsigned char outline = solved ? (blink ? 46 : 22) : 245;
    for (int y = 0; y < TH; y++)
        for (int x = 0; x < TW; x++) {
            texW[y][x].c = ' ';
            texW[y][x].fg = 16;
            texW[y][x].bg = 16;
            texW[y][x].tag = 2;
            texW[y][x].slot = 0;
        }
        for (int s = 0; s < 4; s++) {
            int bx = 2 + s * 14;
            for (int y = 0; y < TH; y++)
                for (int x = 0; x < 13; x++) {
                    Cell *c = &texW[y][bx + x];
                    c->slot = (unsigned char)(s + 1);
                    if (y == 0 || y == TH - 1 || x == 0 || x == 12) {
                        c->bg = outline; c->fg = outline; c->tag = 3;
                    }
                }
                const char *label = "?";
            unsigned char fg = 255;
            if (guess[s] >= 0) { label = COLORS[guess[s]].label; fg = COLORS[guess[s]].fg; }
            int n = (int)strlen(label);
            int lx = bx + 1 + (n == 1 ? 3 : 0);
            for (int k = 0; k < n; k++) {
                const char *g = glyph(label[k]);
                for (int gy = 0; gy < 7; gy++)
                    for (int gx = 0; gx < 5; gx++)
                        if (g[gy * 5 + gx] == '#') {
                            Cell *c = &texW[2 + gy][lx + k * 6 + gx];
                            c->c = '#';
                            c->fg = fg;
                            if (guess[s] == 7) c->tag = 1; /* Bl letter: white outline */
                        }
            }
        }
}

/* ---------- HUD ---------- */

/* big slanted digits for the timer: '1'..'9','0',':' */
static const char *ART[11][5] = {
    {"   ___", "  <  /", "  / / ", " / /  ", "/_/   "},
    {"   ___ ", "  |__ \\", "  __/ /", " / __/ ", "/____/ "},
    {"   _____", "  |__  /", "   /_ < ", " ___/ / ", "/____/  "},
    {"   __ __", "  / // /", " / // /_", "/__  __/", "  /_/   "},
    {"    ______", "   / ____/", "  /___ \\  ", " ____/ /  ", "/_____/   "},
    {"   _____", "  / ___/", " / __ \\ ", "/ /_/ / ", "\\____/  "},
    {" _____", "/__  /", "  / / ", " / /  ", "/_/   "},
    {"   ____ ", "  ( __ )", " / __  |", "/ /_/ / ", "\\____/  "},
    {"   ____ ", "  / __ \\", " / /_/ /", " \\__, / ", "/____/  "},
    {"   ____ ", "  / __ \\", " / / / /", "/ /_/ / ", "\\____/  "},
    {"     ", "   _ ", "  (_)", " _   ", "(_)  "}
};
static const int ART_W[11] = { 6, 7, 8, 8, 10, 8, 6, 8, 8, 8, 5 };

static int art_index(char c) {
    if (c >= '1' && c <= '9') return c - '1';
    if (c == '0') return 9;
    if (c == ':') return 10;
    return -1;
}

static int art_width(const char *s) {
    int w = 0;
    for (; *s; s++) {
        int i = art_index(*s);
        if (i < 0) continue;
        if (w) w++; /* 1 column between glyphs */
            w += ART_W[i];
    }
    return w;
}

static void put_cell(Cell *screen, int W, int rows, int x, int y, char c,
                     unsigned char fg, unsigned char bg) {
    if (x < 0 || y < 0 || x >= W || y >= rows) return;
    Cell *p = &screen[(size_t)y * W + x];
    p->c = c;
    p->fg = fg;
    p->bg = bg;
    p->tag = 0;
    p->slot = 0;
                     }

                     static void draw_art(Cell *screen, int W, int rows, int x0, int y0, const char *s,
                                          unsigned char fg, unsigned char bg) {
                         int x = x0;
                         for (; *s; s++) {
                             int i = art_index(*s);
                             if (i < 0) continue;
                             for (int r = 0; r < 5; r++)
                                 for (int c = 0; c < ART_W[i]; c++) {
                                     char ch = ART[i][r][c];
                                     if (ch != ' ') put_cell(screen, W, rows, x + c, y0 + r, ch, fg, bg);
                                 }
                                 x += ART_W[i] + 1;
                         }
                                          }

                                          static void draw_text(Cell *screen, int W, int rows, int x, int y, const char *s,
                                                                unsigned char fg, unsigned char bg) {
                                              for (; *s; s++, x++) put_cell(screen, W, rows, x, y, *s, fg, bg);
                                                                }

                                                                /* Large italic-style Depth HUD. Lettering is 5x5; digits reuse the timer's
                                                                 * large slanted ART font so the whole label has one visual weight. */
                                                                static const char *DEPTH_LOGO[6] = {
                                                                    "    ____             __  __  ",
                                                                    "   / __ \\___  ____  / /_/ /_ ",
                                                                    "  / / / / _ \\/ __ \\/ __/ __ \\",
                                                                    " / /_/ /  __/ /_/ / /_/ / / /",
                                                                    "/_____/\\___/ .___/\\__/_/ /_/ ",
                                                                    "          /_/                "
                                                                };

                                                                /* Approximate hex colours in xterm-256:
                                                                 * 1: light grey 250
                                                                 * 2: #6F4180 → 97
                                                                 * 3: #283B59 → 24
                                                                 * 4: #82584A → 95
                                                                 * 5: #4A8259 → 65
                                                                 * 6: #824A60 → 95
                                                                 * 7: #620909 → 52
                                                                 */
                                                                static unsigned char level_color(int level) {
                                                                    switch (level) {
                                                                        case 2: return 97;
                                                                        case 3: return 24;
                                                                        case 4: return 95;
                                                                        case 5: return 65;
                                                                        case 6: return 95;
                                                                        case 7: return 52;
                                                                        default:
                                                                            if (level <= 1) return 250;
                                                                            /* levels 8+ : random low-brightness but still visible xterm-256 colours.
                                                                             * Prefer the darker end of the 6x6x6 cube (indices that are not near white). */
                                                                            {
                                                                                /* deterministic per level so the same Depth N always looks the same */
                                                                                unsigned h = (unsigned)level * 2654435761u;
                                                                                h ^= h >> 16;
                                                                                /* pick from a pool of darker colours: 17-52 (dark blues/reds/greens),  tail of cube */
                                                                                static const unsigned char dark[] = {
                                                                                    17,18,19,22,23,24,25,28,29,30,52,53,54,58,59,60,
                                                                                    61,64,65,66,88,89,90,94,95,96,124,125,130,131,160,166
                                                                                };
                                                                                return dark[h % (sizeof dark / sizeof dark[0])];
                                                                            }
                                                                    }
                                                                }

                                                                static void draw_depth(Cell *screen, int W, int rows, int level) {
                                                                    /* DEPTH_LOGO is 6 lines × 29 cols; level digits use the slanted ART font (5 rows high).
                                                                     * We fill a solid black rectangle first so wall texture cannot show through the
                                                                     * gaps inside the letters (that was causing the "split" look). */
                                                                    int logo_w = 29;
                                                                    char level_text[3] = {
                                                                        (char)('0' + (level / 10) % 10),
                                                                        (char)('0' + level % 10),
                                                                        0
                                                                    };
                                                                    int num_w = art_width(level_text); /* actual pixel width of the digits */
                                                                    int gap = 2;
                                                                    int total_w = logo_w + gap + num_w;
                                                                    /* 4 cells of right padding (was 2) so the block sits clear of the edge */
                                                                    int x0 = W - total_w - 4;
                                                                    if (x0 < 0) x0 = 0;
                                                                    int y0 = 1;
                                                                    unsigned char fg = level_color(level);
                                                                    unsigned char bg = 16;

                                                                    /* solid black backdrop – every cell, including the “holes” inside
                                                                     * letters – so wall texture can never show through */
                                                                    for (int y = y0 - 1; y < y0 + 6; y++)
                                                                        for (int x = x0 - 1; x < x0 + total_w + 2; x++)
                                                                            put_cell(screen, W, rows, x, y, ' ', 0, bg);

                                                                    /* logo glyphs */
                                                                    for (int ly = 0; ly < 6; ly++) {
                                                                        const char *line = DEPTH_LOGO[ly];
                                                                        for (int lx = 0; line[lx]; lx++) {
                                                                            char ch = line[lx];
                                                                            if (ch != ' ')
                                                                                put_cell(screen, W, rows, x0 + lx, y0 + ly, ch, fg, bg);
                                                                        }
                                                                    }
                                                                    /* level number */
                                                                    int x = x0 + logo_w + gap;
                                                                    draw_art(screen, W, rows, x, y0, level_text, fg, bg);
                                                                }

                                                                /* countdown timer: white slanted digits on a black rectangle, top centre */
                                                                static void draw_timer(Cell *screen, int W, int rows, int avoid_left, int secs) {
                                                                    char buf[16];
                                                                    snprintf(buf, sizeof buf, "%d:%02d", secs / 60, secs % 60);
                                                                    int tw = art_width(buf);
                                                                    int x0 = (W - tw) / 2;
                                                                    if (x0 - 2 < avoid_left) x0 = avoid_left + 2;   /* keep clear of the minimap */
                                                                        if (x0 + tw + 2 > W) x0 = W - tw - 2;
                                                                        if (x0 < 2) x0 = 2;
                                                                        for (int y = 0; y < 7; y++)
                                                                            for (int x = x0 - 2; x < x0 + tw + 2; x++)
                                                                                put_cell(screen, W, rows, x, y, ' ', 255, 16);
                                                                    draw_art(screen, W, rows, x0, 1, buf, 255, 16);
                                                                }

                                                                /* stamina bar at the bottom centre; text turns red when low */
                                                                static void draw_stamina(Cell *screen, int W, int rows, double stamina, int low) {
                                                                    int barLen = W - 26;
                                                                    if (barLen > 30) barLen = 30;
                                                                    if (barLen < 8) barLen = 8;
                                                                    int total = 9 + 1 + barLen + 1 + 5;
                                                                    int x0 = (W - total) / 2;
                                                                    if (x0 < 0) x0 = 0;
                                                                    int y = rows - 2;
                                                                    if (y < 0) y = 0;
                                                                    unsigned char tfg = low ? 196 : 255;
                                                                    for (int x = x0 - 1; x <= x0 + total; x++) put_cell(screen, W, rows, x, y, ' ', 255, 16);
                                                                    draw_text(screen, W, rows, x0, y, "STAMINA [", tfg, 16);
                                                                    int filled = (int)(stamina / 100.0 * barLen + 0.5);
                                                                    for (int i = 0; i < barLen; i++)
                                                                        put_cell(screen, W, rows, x0 + 9 + i, y, ' ', 255,
                                                                                 i < filled ? (low ? 196 : 34) : 238);
                                                                        put_cell(screen, W, rows, x0 + 9 + barLen, y, ']', tfg, 16);
                                                                    char num[16];
                                                                    snprintf(num, sizeof num, " %3d ", (int)(stamina + 0.5));
                                                                    draw_text(screen, W, rows, x0 + 9 + barLen + 1, y, num, tfg, 16);
                                                                }

                                                                /* small Minecraft-style crosshair (white plus) in the middle of the view */
                                                                static void draw_crosshair(Cell *screen, int W, int rows) {
                                                                    int cx = W / 2, cy = rows / 2;
                                                                    for (int x = cx - 3; x <= cx + 2; x++) put_cell(screen, W, rows, x, cy, ' ', 255, 255);
                                                                    for (int y = cy - 1; y <= cy + 1; y++) {
                                                                        put_cell(screen, W, rows, cx - 1, y, ' ', 255, 255);
                                                                        put_cell(screen, W, rows, cx, y, ' ', 255, 255);
                                                                    }
                                                                }

                                                                /* "YOU LOSE" screen */
                                                                static void draw_end(Cell *screen, int W, int rows, const char *msg, unsigned char col, const char *hint) {
                                                                    for (int i = 0; i < W * rows; i++) { screen[i].c = ' '; screen[i].fg = 0; screen[i].bg = 16; screen[i].tag = 0; screen[i].slot = 0; }

                                                                    int n = (int)strlen(msg);
                                                                    int sx = (W >= n * 12 + 4) ? 2 : 1;                 /* horizontal scale */
                                                                    int letterW = 5 * sx + 2;
                                                                    int total = n * letterW - 2;
                                                                    int x0 = (W - total) / 2, y0 = rows / 2 - 4;
                                                                    for (int k = 0; k < n; k++) {
                                                                        const char *g = glyph(msg[k]);
                                                                        if (msg[k] == ' ') continue;
                                                                        for (int gy = 0; gy < 7; gy++)
                                                                            for (int gx = 0; gx < 5; gx++)
                                                                                if (g[gy * 5 + gx] == '#')
                                                                                    for (int d = 0; d < sx; d++)
                                                                                        put_cell(screen, W, rows, x0 + k * letterW + gx * sx + d, y0 + gy, '#', col, 16);
                                                                    }

                                                                    draw_text(screen, W, rows, (W - (int)strlen(hint)) / 2, y0 + 9, hint, 245, 16);
                                                                }

                                                                /* ---------- terminal handling ---------- */

                                                                static struct termios orig_term;
                                                                static int term_raw = 0;

                                                                static void restore_terminal(void) {
                                                                    if (term_raw) {
                                                                        tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_term);
                                                                        term_raw = 0;
                                                                    }
                                                                    /* reset colors, show cursor, leave alternate screen */
                                                                    printf("\x1b[?1006l\x1b[?1000l\x1b[<u\x1b[0m\x1b[?25h\x1b[?1049l");
                                                                    fflush(stdout);
                                                                }

                                                                static void on_signal(int sig) {
                                                                    (void)sig;
                                                                    restore_terminal();
                                                                    _exit(0);
                                                                }

                                                                static void enter_raw(void) {
                                                                    if (!isatty(STDIN_FILENO)) return;
                                                                    tcgetattr(STDIN_FILENO, &orig_term);
                                                                    struct termios raw = orig_term;
                                                                    raw.c_lflag &= ~(ICANON | ECHO);
                                                                    raw.c_cc[VMIN] = 0;   /* non-blocking read */
                                                                    raw.c_cc[VTIME] = 0;
                                                                    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
                                                                    term_raw = 1;
                                                                    /* alt screen, hide cursor, ask for kitty keyboard events (press/release) */
                                                                    printf("\x1b[?1049h\x1b[>11u\x1b[?25l\x1b[2J\x1b[?1000h\x1b[?1006h");
                                                                    fflush(stdout);
                                                                    atexit(restore_terminal);
                                                                    signal(SIGINT, on_signal);
                                                                    signal(SIGTERM, on_signal);
                                                                }

                                                                static void term_size(int *w, int *h) {
                                                                    struct winsize ws;
                                                                    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
                                                                        *w = ws.ws_col;
                                                                        *h = ws.ws_row;
                                                                    } else {
                                                                        const char *c = getenv("COLUMNS"), *l = getenv("LINES");
                                                                        *w = c ? atoi(c) : 80;
                                                                        *h = l ? atoi(l) : 24;
                                                                        if (*w < 10) *w = 80;
                                                                        if (*h < 4) *h = 24;
                                                                    }
                                                                }

                                                                static double now_sec(void) {
                                                                    struct timespec ts;
                                                                    clock_gettime(CLOCK_MONOTONIC, &ts);
                                                                    return ts.tv_sec + ts.tv_nsec * 1e-9;
                                                                }

                                                                /* ---------- map ---------- */
                                                                /* ---------- terminal intro cutscene ---------- */

                                                                typedef struct {
                                                                    const char *log;
                                                                    int speaker;               /* 1 = yellow, 2 = cyan, 0 = no subtitle */
                                                                    const char *subtitle;
                                                                    double seconds;
                                                                } IntroBeat;

                                                                static void intro_render(const char log[][160], int nlog,
                                                                                         int speaker, const char *subtitle, int show_cursor) {
                                                                    int w, h;
                                                                    term_size(&w, &h);
                                                                    if (w > 500) w = 500;
                                                                    if (h > 200) h = 200;
                                                                    if (w < 10) w = 80;
                                                                    if (h < 8) h = 24;

                                                                    int rows = h - 1;
                                                                    printf("\x1b[2J\x1b[H");
                                                                    printf("\x1b[38;5;244mBRUG  /  TERMINAL  /  17-11-2017\x1b[0m\n");
                                                                    printf("\x1b[38;5;240m-----------------------------------------------\x1b[0m\n");

                                                                    int max_log = rows - 6;
                                                                    if (max_log < 1) max_log = 1;
                                                                    int start = nlog > max_log ? nlog - max_log : 0;

                                                                    for (int i = start; i < nlog; i++) {
                                                                        printf("\x1b[38;5;250m%.*s\x1b[0m\n", w, log[i]);
                                                                    }

                                                                    if (show_cursor && nlog > 0 && ((int)(now_sec() * 2.0) & 1) == 0) {
                                                                        int cursor_y = 3 + (nlog - 1 - start);
                                                                        int cursor_x = (int)strlen(log[nlog - 1]);
                                                                        if (cursor_x >= w) cursor_x = w - 1;
                                                                        printf("\x1b[%d;%dH\x1b[1;37m_\x1b[0m",
                                                                               cursor_y, cursor_x + 1);
                                                                    }

                                                                    int subtitle_y = rows - 2;
                                                                    if (subtitle_y < 1) subtitle_y = 1;
                                                                    printf("\x1b[%d;1H\x1b[38;5;240m", subtitle_y);
                                                                    for (int x = 0; x < w; x++) putchar('-');
                                                                    printf("\x1b[0m");

                                                                    if (subtitle && *subtitle) {
                                                                        const char *color = speaker == 1 ? "\x1b[1;33m" :
                                                                        speaker == 2 ? "\x1b[1;36m" : "\x1b[1;37m";
                                                                        int len = (int)strlen(subtitle);
                                                                        int x = (w - len) / 2;
                                                                        if (x < 0) x = 0;
                                                                        printf("\x1b[%d;%dH%s%.*s\x1b[0m",
                                                                               rows - 1, x + 1, color, w - x, subtitle);
                                                                    }

                                                                    fflush(stdout);
                                                                    }

                                                                    static void intro_push(char log[][160], int *nlog, const char *line) {
                                                                        if (!line) return;

                                                                        if (*nlog >= 40) {
                                                                            memmove(log, log + 1, 39 * sizeof log[0]);
                                                                            *nlog = 39;
                                                                        }

                                                                        snprintf(log[*nlog], sizeof log[*nlog], "%s", line);
                                                                        (*nlog)++;
                                                                    }

                                                                    static void intro_wait(double seconds) {
                                                                        double until = now_sec() + seconds;
                                                                        while (now_sec() < until) {
                                                                            struct timespec ts = {0, 20000000L};
                                                                            nanosleep(&ts, NULL);
                                                                        }
                                                                    }

                                                                    static int intro_skip_prompt(void) {
                                                                        const char *msg = "FLASHING LIGHTS! Press P within 2 seconds to skip the intro";
                                                                        double until = now_sec() + 2.0;
                                                                        unsigned char input[32];

                                                                        tcflush(STDIN_FILENO, TCIFLUSH);

                                                                        while (now_sec() < until) {
                                                                            int w, h;
                                                                            term_size(&w, &h);

                                                                            printf("\x1b[2J\x1b[H");
                                                                            int y = h / 2;
                                                                            int x = (w - (int)strlen(msg)) / 2;
                                                                            if (x < 0) x = 0;
                                                                            printf("\x1b[%d;%dH\x1b[1;37m%s\x1b[0m",
                                                                                y, x + 1, msg);
                                                                            fflush(stdout);

                                                                            ssize_t n = read(STDIN_FILENO, input, sizeof input);
                                                                            for (ssize_t i = 0; i < n; i++) {
                                                                                if (input[i] == 'p' || input[i] == 'P')
                                                                                    return 1;
                                                                            }

                                                                            struct timespec ts = {0, 30000000L};
                                                                            nanosleep(&ts, NULL);
                                                                        }

                                                                        return 0;
                                                                    }

                                                                    static void intro_type_log(char log[][160], int *nlog, const char *line,
                                                                                            int speaker, const char *subtitle) {
                                                                        if (!line || !*line) return;

                                                                        intro_push(log, nlog, line);
                                                                        int index = *nlog - 1;
                                                                        int len = (int)strlen(line);

                                                                        for (int k = 0; k <= len; k++) {
                                                                            snprintf(log[index], sizeof log[index], "%.*s", k, line);
                                                                            intro_render((const char (*)[160])log, *nlog,
                                                                                        speaker, subtitle, k < len);

                                                                            double delay = 0.035 +
                                                                            (double)((k * 17 + len * 7) % 35) / 1000.0;
                                                                            intro_wait(delay);
                                                                        }
                                                                                            }

                                                                                            /* Full-screen tearing and corruption glitch. */
                                                                                            static void intro_glitch(const char log[][160], int nlog) {
                                                                                                int w, h;
                                                                                                term_size(&w, &h);
                                                                                                if (w < 10) w = 80;
                                                                                                if (h < 8) h = 24;

                                                                                                const char noise[] = "#%&@/\\|[]{}<>!?";
                                                                                                double until = now_sec() + 4.0;
                                                                                                unsigned frame = 0;

                                                                                                printf("\x1b[2J\x1b[H");

                                                                                                while (now_sec() < until) {
                                                                                                    for (int y = 0; y < h; y++) {
                                                                                                        unsigned hash =
                                                                                                        frame * 2654435761u +
                                                                                                        (unsigned)y * 2246822519u;

                                                                                                        const char *src = "";
                                                                                                        if (nlog > 0) {
                                                                                                            int row = (int)((hash >> 8) % (unsigned)nlog);
                                                                                                            src = log[row];
                                                                                                        }

                                                                                                        int src_len = (int)strlen(src);
                                                                                                        int offset = src_len ?
                                                                                                        (int)((hash >> 16) % (unsigned)src_len) : 0;
                                                                                                        int shift = (int)(hash % 25u) - 12;
                                                                                                        int color = (hash & 1u) ? 196 : 51;
                                                                                                        int band = ((y + (int)(frame / 2)) % 5 == 0) ||
                                                                                                        ((y * 3 + (int)frame) % 11 == 0);

                                                                                                        printf("\x1b[%d;1H\x1b[38;5;%dm",
                                                                                                                y + 1, color);

                                                                                                        for (int x = 0; x < w; x++) {
                                                                                                            int sx = x - shift + offset;
                                                                                                            unsigned pixel = hash + (unsigned)x * 31u;

                                                                                                            if (pixel % 19u == 0u) {
                                                                                                                putchar(noise[pixel %
                                                                                                                (sizeof noise - 1)]);
                                                                                                            } else if (band && src_len > 0 &&
                                                                                                                sx >= 0 && sx < src_len &&
                                                                                                                pixel % 4u != 0u) {
                                                                                                                putchar(src[sx]);
                                                                                                                } else if (pixel % 7u == 0u) {
                                                                                                                    putchar(noise[(pixel >> 3) %
                                                                                                                    (sizeof noise - 1)]);
                                                                                                                } else {
                                                                                                                    putchar(' ');
                                                                                                                }
                                                                                                        }

                                                                                                        printf("\x1b[0m");
                                                                                                    }

                                                                                                    if ((frame % 4) == 0 && h >= 3) {
                                                                                                        const char *msg = "TIME CONTINUITY ERROR";
                                                                                                        int x = (w - (int)strlen(msg)) / 2;
                                                                                                        if (x < 0) x = 0;

                                                                                                        printf("\x1b[%d;%dH\x1b[1;31m%.*s\x1b[0m",
                                                                                                                h / 2, x + 1, w - x, msg);
                                                                                                    }

                                                                                                    fflush(stdout);
                                                                                                    frame++;

                                                                                                    struct timespec ts = {0, 85000000L};
                                                                                                    nanosleep(&ts, NULL);
                                                                                                }

                                                                                                printf("\x1b[2J\x1b[H");
                                                                                                fflush(stdout);
                                                                                                intro_wait(0.35);
                                                                                            }

                                                                                            /* Called after enter_raw(), before the existing title/menu screen. */
                                                                                            static void run_intro(int interactive) {
                                                                                                if (!interactive || intro_skip_prompt())
                                                                                                    return;

                                                                                                static const IntroBeat script[] = {
                                                                                                    {"$ ls -lah /media/USB", 0, NULL, 1.0},
                                                                                                    {"-rw-------  1 root root 35.3TB wastedworlds.sbd", 0, NULL, 1.3},
                                                                                                    {"", 1, "\"You tell me who this belonged to.\"", 1.8},
                                                                                                    {"", 2, "\"I don't know.\"", 1.3},
                                                                                                    {"$ file /media/USB", 0, NULL, 0.8},
                                                                                                    {"USB drive: 250 MB  |  filesystem: unknown  |  image claims: 35.3 TB", 0, NULL, 1.5},
                                                                                                    {"", 1, "\"Apparently it's a bootable USB drive. Surprisingly old.\"", 1.9},
                                                                                                    {"", 2, "\"Why do you think something interesting is in there?\"", 1.8},
                                                                                                    {"", 1, "\"It belonged to #####. There has to be something important inside.\"", 2.0},
                                                                                                    {"", 2, "\"What if it's a trap?\"", 1.4},
                                                                                                    {"", 1, "\"Then tell me why it boots only on this thirty-year-old computer.\"", 1.9},
                                                                                                    {"$ boot /media/USB", 0, NULL, 1.2},
                                                                                                    {"BOOT FAILED: no bootable device found", 0, NULL, 1.4},
                                                                                                    {"$ mount /media/USB", 0, NULL, 0.9},
                                                                                                    {"mount: mounted as read-only USB storage", 0, NULL, 1.1},
                                                                                                    {"", 1, "\"Well, it should boot. But apparently it's not booting.\"", 1.7},
                                                                                                    {"kernel: segmentation fault in wastedworlds.sbd", 0, NULL, 1.5},
                                                                                                    {"", 2, "\"What's an sbd? And why is this 35 terabytes?\"", 1.7},
                                                                                                    {"", 2, "\"The drive is only 250 megabytes.\"", 1.5},
                                                                                                    {"", 1, "\"I don't know. Says here it stands for...\"", 1.6},
                                                                                                    {"$ strings wastedworlds.sbd | grep -i sbd", 0, NULL, 1.1},
                                                                                                    {"SBD: spiritual body deprivation", 0, NULL, 1.4},
                                                                                                    {"", 1, "\"Spooky.\"", 1.1},
                                                                                                    {"", 2, "\"What happens if you run it?\"", 1.5},
                                                                                                    {"", 1, "\"Does it even run? Let me try it out.\"", 1.6},
                                                                                                    {"$ ./wastedworlds.sbd", 0, NULL, 1.2},
                                                                                                    {"FATAL: parse error in one's life", 0, NULL, 0.9},
                                                                                                    {"FATAL: time continuity abolished for human #####", 0, NULL, 0.8},
                                                                                                    {"FATAL: integer overflow at line 2147483647", 0, NULL, 0.8},
                                                                                                };

                                                                                                char log[40][160] = {{0}};
                                                                                                int nlog = 0;

                                                                                                for (size_t i = 0;
                                                                                                        i < sizeof script / sizeof script[0];
                                                                                                i++) {
                                                                                                    const char *line = script[i].log;

                                                                                                    if (line && *line) {
                                                                                                        if (line[0] == '$' && line[1] == ' ') {
                                                                                                            /* Commands are typed character by character. */
                                                                                                            intro_type_log(log, &nlog, line,
                                                                                                                            script[i].speaker,
                                                                                                                            script[i].subtitle);
                                                                                                        } else {
                                                                                                            /* Results, errors and status lines appear instantly. */
                                                                                                            intro_push(log, &nlog, line);
                                                                                                            intro_render((const char (*)[160])log, nlog,
                                                                                                                            script[i].speaker,
                                                                                                                            script[i].subtitle, 0);
                                                                                                        }
                                                                                                    } else {
                                                                                                        /* Empty dialogue beat: terminal stays visible. */
                                                                                                        intro_render((const char (*)[160])log, nlog,
                                                                                                                        script[i].speaker,
                                                                                                                        script[i].subtitle, 0);
                                                                                                    }

                                                                                                    intro_wait(script[i].seconds * 1.5);
                                                                                                }

                                                                                                intro_glitch((const char (*)[160])log, nlog);

                                                                                                intro_push(log, &nlog, "CONNECTION LOST");
                                                                                                intro_push(log, &nlog, "");
                                                                                                intro_push(log, &nlog,
                                                                                                            "You are not supposed to be here.");
                                                                                                intro_push(log, &nlog,
                                                                                                            "No one has allowed you to be in such a universe.");
                                                                                                intro_push(log, &nlog,
                                                                                                            "You are between no worlds you know, "
                                                                                                            "yet they are familiar to you.");
                                                                                                intro_push(log, &nlog, "");
                                                                                                intro_push(log, &nlog,
                                                                                                            "Time is an illusion in this place.");

                                                                                                intro_render((const char (*)[160])log, nlog,
                                                                                                                0, NULL, 0);

                                                                                                intro_wait(5.0);

                                                                                                tcflush(STDIN_FILENO, TCIFLUSH);
                                                                                                printf("\x1b[2J\x1b[H");
                                                                                                fflush(stdout);
                                                                                            }
                                                                //

                                                                static int is_wall(int x, int y) {
                                                                    if (x < 0 || y < 0 || y >= mapH || x >= mapW) return 1;
                                                                    return maze[y][x] == '#';
                                                                }

                                                                /* ---------- procedural maze (levels 8+, Infinite, --level N>=8) ---------- */
                                                                /* 88x88, fully connected, no closed rooms.
                                                                 * Guarantees: S, D (>=40 away), E on edge next to '.', W next to '.', 5 digit candidates next to '.'.
                                                                 */
                                                                static int gen_is_open(int x, int y) {
                                                                    if (x < 1 || y < 1 || x >= mapW - 1 || y >= mapH - 1) return 0;
                                                                    return maze[y][x] == '.';
                                                                }
                                                                static int gen_adj_open(int x, int y) {
                                                                    static const int dx[4] = {1,-1,0,0}, dy[4] = {0,0,1,-1};
                                                                    for (int k = 0; k < 4; k++)
                                                                        if (gen_is_open(x + dx[k], y + dy[k])) return 1;
                                                                        return 0;
                                                                }
                                                                static void gen_carve(int x, int y) {
                                                                    if (x < 1 || y < 1 || x >= mapW - 1 || y >= mapH - 1) return;
                                                                    maze[y][x] = '.';
                                                                }
                                                                /* recursive backtracker on a coarse grid to guarantee connectivity */
                                                                static void gen_maze_dfs(int cx, int cy, int *visited) {
                                                                    static const int DX[4] = {2, -2, 0, 0}, DY[4] = {0, 0, 2, -2};
                                                                    int order[4] = {0,1,2,3};
                                                                    for (int i = 3; i > 0; i--) { int j = rand() % (i + 1); int t = order[i]; order[i] = order[j]; order[j] = t; }
                                                                    visited[cy * mapW + cx] = 1;
                                                                    gen_carve(cx, cy);
                                                                    for (int k = 0; k < 4; k++) {
                                                                        int nx = cx + DX[order[k]], ny = cy + DY[order[k]];
                                                                        if (nx < 1 || ny < 1 || nx >= mapW - 1 || ny >= mapH - 1) continue;
                                                                        if (visited[ny * mapW + nx]) continue;
                                                                        /* carve the wall between */
                                                                        gen_carve(cx + DX[order[k]] / 2, cy + DY[order[k]] / 2);
                                                                        gen_maze_dfs(nx, ny, visited);
                                                                    }
                                                                }
                                                                static int generate_maze(double *sx, double *sy) {
                                                                    mapW = 88;
                                                                    mapH = 88;
                                                                    /* fill with walls */
                                                                    for (int y = 0; y < mapH; y++) {
                                                                        for (int x = 0; x < mapW; x++) maze[y][x] = '#';
                                                                        maze[y][mapW] = 0;
                                                                    }
                                                                    /* visited for DFS on odd cells */
                                                                    int *visited = calloc((size_t)mapW * mapH, sizeof(int));
                                                                    if (!visited) return 0;
                                                                    /* start DFS from a random odd cell */
                                                                    int startx = 1 + 2 * (rand() % ((mapW - 2) / 2));
                                                                    int starty = 1 + 2 * (rand() % ((mapH - 2) / 2));
                                                                    gen_maze_dfs(startx, starty, visited);
                                                                    free(visited);

                                                                    /* extra random carves to open the maze a bit more (still connected) */
                                                                    for (int i = 0; i < mapW * mapH / 8; i++) {
                                                                        int x = 1 + rand() % (mapW - 2);
                                                                        int y = 1 + rand() % (mapH - 2);
                                                                        if (maze[y][x] == '#' && gen_adj_open(x, y))
                                                                            maze[y][x] = '.';
                                                                    }

                                                                    /* collect open cells */
                                                                    int opens[88 * 88];
                                                                    int nopen = 0;
                                                                    for (int y = 1; y < mapH - 1; y++)
                                                                        for (int x = 1; x < mapW - 1; x++)
                                                                            if (maze[y][x] == '.') opens[nopen++] = y * mapW + x;
                                                                            if (nopen < 100) return 0; /* safety */

                                                                                /* place S */
                                                                                int si = opens[rand() % nopen];
                                                                            int sx_ = si % mapW, sy_ = si / mapW;
                                                                        maze[sy_][sx_] = 'S';
                                                                    *sx = sx_ + 0.5; *sy = sy_ + 0.5;

                                                                    /* place D at least 40 Manhattan cells away */
                                                                    int best_d = -1, dx_ = -1, dy_ = -1;
                                                                    for (int tries = 0; tries < 2000; tries++) {
                                                                        int oi = opens[rand() % nopen];
                                                                        int ox = oi % mapW, oy = oi / mapW;
                                                                        if (ox == sx_ && oy == sy_) continue;
                                                                        int dist = abs(ox - sx_) + abs(oy - sy_);
                                                                        if (dist >= 40 && dist > best_d) {
                                                                            best_d = dist; dx_ = ox; dy_ = oy;
                                                                            if (dist >= 55) break; /* good enough */
                                                                        }
                                                                    }
                                                                    if (dx_ < 0) { /* fallback farthest */
                                                                        for (int i = 0; i < nopen; i++) {
                                                                            int ox = opens[i] % mapW, oy = opens[i] / mapW;
                                                                            int dist = abs(ox - sx_) + abs(oy - sy_);
                                                                            if (dist > best_d) { best_d = dist; dx_ = ox; dy_ = oy; }
                                                                        }
                                                                    }
                                                                    maze[dy_][dx_] = 'D';
                                                                    dX = dx_; dY = dy_;

                                                                    /* place E on an edge, adjacent to open */
                                                                    int placed_e = 0;
                                                                    for (int tries = 0; tries < 5000 && !placed_e; tries++) {
                                                                        int edge = rand() % 4;
                                                                        int ex, ey;
                                                                        if (edge == 0) { ex = 0; ey = 1 + rand() % (mapH - 2); }
                                                                        else if (edge == 1) { ex = mapW - 1; ey = 1 + rand() % (mapH - 2); }
                                                                        else if (edge == 2) { ey = 0; ex = 1 + rand() % (mapW - 2); }
                                                                        else { ey = mapH - 1; ex = 1 + rand() % (mapW - 2); }
                                                                        if (gen_adj_open(ex, ey)) {
                                                                            maze[ey][ex] = 'E';
                                                                            exitX = ex; exitY = ey;
                                                                            placed_e = 1;
                                                                        }
                                                                    }
                                                                    if (!placed_e) { /* force one */
                                                                        maze[0][mapW / 2] = 'E'; exitX = mapW / 2; exitY = 0;
                                                                        if (mapH > 1) maze[1][mapW / 2] = '.';
                                                                    }

                                                                    /* place W adjacent to open */
                                                                    int placed_w = 0;
                                                                    for (int tries = 0; tries < 3000 && !placed_w; tries++) {
                                                                        int oi = opens[rand() % nopen];
                                                                        int ox = oi % mapW, oy = oi / mapW;
                                                                        if ((ox == sx_ && oy == sy_) || (ox == dx_ && oy == dy_)) continue;
                                                                        /* turn a neighbouring wall into W if possible */
                                                                        static const int dx4[4] = {1,-1,0,0}, dy4[4] = {0,0,1,-1};
                                                                        int k = rand() % 4;
                                                                        int wx = ox + dx4[k], wy = oy + dy4[k];
                                                                        if (wx > 0 && wy > 0 && wx < mapW - 1 && wy < mapH - 1 && maze[wy][wx] == '#') {
                                                                            maze[wy][wx] = 'W';
                                                                            wX = wx; wY = wy;
                                                                            placed_w = 1;
                                                                        }
                                                                    }
                                                                    if (!placed_w) {
                                                                        /* fallback near centre */
                                                                        wX = mapW / 2; wY = mapH / 2;
                                                                        maze[wY][wX] = 'W';
                                                                    }

                                                                    /* place 5 digit candidates (walls that are next to open) */
                                                                    digN = 0;
                                                                    for (int tries = 0; tries < 8000 && digN < 5; tries++) {
                                                                        int x = 1 + rand() % (mapW - 2);
                                                                        int y = 1 + rand() % (mapH - 2);
                                                                        if (maze[y][x] != '#') continue;
                                                                        if (!gen_adj_open(x, y)) continue;
                                                                        if ((x == wX && y == wY) || (x == exitX && y == exitY)) continue;
                                                                        maze[y][x] = (char)('0' + (digN % 10));
                                                                        digX[digN] = x; digY[digN] = y;
                                                                        digN++;
                                                                    }
                                                                    /* ensure at least one digit */
                                                                    if (digN == 0) {
                                                                        digX[0] = mapW / 2 + 1; digY[0] = mapH / 2;
                                                                        maze[digY[0]][digX[0]] = '0';
                                                                        digN = 1;
                                                                    }

                                                                    /* final pass: turn remaining special markers into proper values for the rest of the engine
                                                                     * (load_maze style: W/E/D/S/digits already handled above, but digits stay as digits until we convert) */
                                                                    /* convert digits to walls for gameplay (same as load_maze) */
                                                                    for (int i = 0; i < digN; i++) maze[digY[i]][digX[i]] = '#';
                                                                    maze[sy_][sx_] = '.';
                                                                    maze[dy_][dx_] = '.';
                                                                    maze[wY][wX] = '#';
                                                                    maze[exitY][exitX] = '#';

                                                                    codeX = codeY = -1;
                                                                    return 1;
                                                                }

                                                                static int load_maze(const char *path, double *sx, double *sy) {
                                                                    FILE *f = fopen(path, "r");
                                                                    if (!f) return 0;
                                                                    char line[MAX_W + 8];
                                                                    int found = 0;
                                                                    mapH = 0;
                                                                    mapW = 0;
                                                                    digN = 0;
                                                                    while (fgets(line, sizeof line, f) && mapH < MAX_H) {
                                                                        size_t n = strlen(line);
                                                                        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
                                                                        if (n == 0) continue;
                                                                        if ((int)n > MAX_W) n = MAX_W;
                                                                        memcpy(maze[mapH], line, n);
                                                                        maze[mapH][n] = 0;
                                                                        for (size_t i = 0; i < n; i++) {
                                                                            char c = maze[mapH][i];
                                                                            if (c == 'W' && wX < 0) {
                                                                                wX = (int)i; wY = mapH; maze[mapH][i] = '#';
                                                                            } else if (c == 'E' && exitX < 0) {
                                                                                exitX = (int)i; exitY = mapH; maze[mapH][i] = '#';
                                                                            } else if (c == 'D' && dX < 0) {
                                                                                dX = (int)i; dY = mapH; maze[mapH][i] = '.';
                                                                            } else if (c == 'S' && !found) {
                                                                                *sx = i + 0.5;
                                                                                *sy = mapH + 0.5;
                                                                                found = 1;
                                                                                maze[mapH][i] = '.';
                                                                            } else if (c >= '0' && c <= '9') {
                                                                                /* digit = wall (shown as '#'), and a candidate code location */
                                                                                if (digN < (int)(sizeof digX / sizeof digX[0])) {
                                                                                    digX[digN] = (int)i;
                                                                                    digY[digN] = mapH;
                                                                                    digN++;
                                                                                }
                                                                                maze[mapH][i] = '#';
                                                                            }
                                                                        }
                                                                        if ((int)n > mapW) mapW = (int)n;
                                                                        mapH++;
                                                                    }
                                                                    fclose(f);
                                                                    /* pad short lines with walls */
                                                                    for (int y = 0; y < mapH; y++) {
                                                                        int n = (int)strlen(maze[y]);
                                                                        for (int x = n; x < mapW; x++) maze[y][x] = '#';
                                                                        maze[y][mapW] = 0;
                                                                    }
                                                                    if (!found) {
                                                                        /* fall back to first empty cell */
                                                                        for (int y = 0; y < mapH && !found; y++)
                                                                            for (int x = 0; x < mapW && !found; x++)
                                                                                if (!is_wall(x, y)) { *sx = x + 0.5; *sy = y + 0.5; found = 1; }
                                                                    }
                                                                    return mapH > 0 && found;
                                                                }

                                                                /* distance to the first wall when looking along angle a from (px,py) */
                                                                static double cast_dist(double px, double py, double a) {
                                                                    double dx = cos(a), dy = sin(a), d = 0;
                                                                    while (d < 64) {
                                                                        d += 0.05;
                                                                        if (is_wall((int)floor(px + dx * d), (int)floor(py + dy * d))) return d;
                                                                    }
                                                                    return d;
                                                                }

                                                                /* ---------- glitch entity ---------- */

                                                                #define ENT_WANDER_SPEED 1.4   /* cells / sec while wandering */
                                                                #define ENT_CHASE_SPEED  2.8   /* cells / sec while chasing (player walks at 3.0, sprints at 5.4) */
                                                                #define ENT_CHASE_RANGE  9.0   /* chases when closer than this, or whenever it has line of sight */
                                                                #define ENT_RADIUS       0.15
                                                                #define ENT_TRACK_TIME   6.0   /* keeps chasing this long after you leave its range / sight */
                                                                #define ENT_KILL_DIST    0.5

                                                                typedef struct {
                                                                    double x, y;
                                                                    int chasing;
                                                                    double track;     /* seconds of chase left once triggered */
                                                                    int has_wp;       /* patrolling toward a destination cell? */
                                                                    int wpx, wpy;     /* the destination cell */
                                                                    double pause;     /* idle time left after arriving */
                                                                    double stuck;     /* seconds spent unable to make progress */
                                                                } Entity;
                                                                static Entity ent;

                                                                #define ENT_PATROL_MIN   15    /* a new destination is at least this many steps of walking away ... */
                                                                #define ENT_PATROL_MAX   90    /* ... and at most this many */
                                                                #define ENT_PAUSE_MIN    0.5   /* idle seconds at each destination (random between MIN and MAX) */
                                                                #define ENT_PAUSE_MAX    2.0

                                                                static int bfs_d[MAX_H][MAX_W];   /* walking distance to the player (used while chasing) */
                                                                static int wp_d[MAX_H][MAX_W];    /* walking distance to the patrol destination */
                                                                static int bfs_q[MAX_H * MAX_W];

                                                                /* walking distance (in cells) from (sx,sy) to every reachable cell; -1 = unreachable */
                                                                static void bfs_fill(int (*d)[MAX_W], int sx, int sy) {
                                                                    memset(d, 0xff, sizeof(int) * MAX_W * (size_t)mapH);
                                                                    if (is_wall(sx, sy)) return;
                                                                    static const int DX[4] = {1, -1, 0, 0}, DY[4] = {0, 0, 1, -1};
                                                                    int head = 0, tail = 0;
                                                                    d[sy][sx] = 0;
                                                                    bfs_q[tail++] = sy * MAX_W + sx;
                                                                    while (head < tail) {
                                                                        int cur = bfs_q[head++];
                                                                        int cx = cur % MAX_W, cy = cur / MAX_W;
                                                                        for (int k = 0; k < 4; k++) {
                                                                            int nx = cx + DX[k], ny = cy + DY[k];
                                                                            if (is_wall(nx, ny) || d[ny][nx] >= 0) continue;
                                                                            d[ny][nx] = d[cy][cx] + 1;
                                                                            bfs_q[tail++] = ny * MAX_W + nx;
                                                                        }
                                                                    }
                                                                }

                                                                static int bfs_cx = -1, bfs_cy = -1;   /* cell the cached bfs_d field was built from (the maze never changes) */
                                                                static void bfs_from(int sx, int sy) {
                                                                    if (sx == bfs_cx && sy == bfs_cy) return;
                                                                    bfs_fill(bfs_d, sx, sy);
                                                                    bfs_cx = sx; bfs_cy = sy;
                                                                }

                                                                /* straight, unobstructed line between two points? */
                                                                static int has_los(double x0, double y0, double x1, double y1) {
                                                                    double dx = x1 - x0, dy = y1 - y0;
                                                                    int n = (int)(sqrt(dx * dx + dy * dy) / 0.1) + 1;
                                                                    for (int i = 0; i <= n; i++) {
                                                                        double f = (double)i / n;
                                                                        if (is_wall((int)floor(x0 + dx * f), (int)floor(y0 + dy * f))) return 0;
                                                                    }
                                                                    return 1;
                                                                }

                                                                /* move with wall sliding (each axis tested separately) */
                                                                static void move_slide(double *x, double *y, double mx, double my, double r) {
                                                                    double nx = *x + mx;
                                                                    if (!is_wall((int)floor(nx + (mx > 0 ? r : -r)), (int)floor(*y - r)) &&
                                                                        !is_wall((int)floor(nx + (mx > 0 ? r : -r)), (int)floor(*y + r)))
                                                                        *x = nx;
                                                                    double ny = *y + my;
                                                                    if (!is_wall((int)floor(*x - r), (int)floor(ny + (my > 0 ? r : -r))) &&
                                                                        !is_wall((int)floor(*x + r), (int)floor(ny + (my > 0 ? r : -r))))
                                                                        *y = ny;
                                                                }

                                                                /* the neighbouring cell that is one step closer to the field's target; 0 if there is none */
                                                                static int next_cell(int (*d)[MAX_W], double *gx, double *gy) {
                                                                    static const int DX[4] = {1, -1, 0, 0}, DY[4] = {0, 0, 1, -1};
                                                                    int cx = (int)floor(ent.x), cy = (int)floor(ent.y);
                                                                    int best = d[cy][cx], bx = -1, by = -1;
                                                                    for (int k = 0; k < 4; k++) {
                                                                        int nx = cx + DX[k], ny = cy + DY[k];
                                                                        if (nx < 0 || ny < 0 || nx >= mapW || ny >= mapH) continue;
                                                                        if (d[ny][nx] >= 0 && (best < 0 || d[ny][nx] < best)) { best = d[ny][nx]; bx = nx; by = ny; }
                                                                    }
                                                                    if (bx < 0) return 0;
                                                                    *gx = bx + 0.5; *gy = by + 0.5;
                                                                    return 1;
                                                                }

                                                                /* choose a random destination somewhere else in the maze (reachable, 15..90 steps of walking away) */
                                                                static void pick_waypoint(void) {
                                                                    int cx = (int)floor(ent.x), cy = (int)floor(ent.y);
                                                                    bfs_fill(wp_d, cx, cy);
                                                                    int pick = -1, seen = 0;
                                                                    for (int pass = 0; pass < 2 && pick < 0; pass++) {   /* pass 1: relaxed minimum if nothing was far enough */
                                                                        int lo = pass == 0 ? ENT_PATROL_MIN : 4, hi = pass == 0 ? ENT_PATROL_MAX : 1000000;
                                                                        for (int y = 0; y < mapH; y++)
                                                                            for (int x = 0; x < mapW; x++) {
                                                                                int dd = wp_d[y][x];
                                                                                if (dd >= lo && dd <= hi && (++seen, rand() % seen == 0)) pick = y * MAX_W + x;   /* reservoir sampling */
                                                                            }
                                                                            seen = 0;
                                                                    }
                                                                    if (pick < 0) { ent.has_wp = 0; ent.pause = 1.0; return; }   /* boxed in: just idle */
                                                                        ent.wpx = pick % MAX_W; ent.wpy = pick / MAX_W;
                                                                        bfs_fill(wp_d, ent.wpx, ent.wpy);                            /* distance field TOWARD the destination */
                                                                        ent.has_wp = 1;
                                                                        ent.stuck = 0;
                                                                }

                                                                static void entity_update(double dt, double px, double py) {
                                                                    double ddx = px - ent.x, ddy = py - ent.y;
                                                                    double d = sqrt(ddx * ddx + ddy * ddy);
                                                                    int los = has_los(ent.x, ent.y, px, py);
                                                                    double gx, gy, speed;

                                                                    if (d < ENT_CHASE_RANGE || los) ent.track = ENT_TRACK_TIME;
                                                                    else if (ent.track > 0) ent.track -= dt;

                                                                    if (ent.track > 0) {
                                                                        /* chase: straight at the player if visible, otherwise follow the shortest path */
                                                                        ent.chasing = 1;
                                                                        speed = ENT_CHASE_SPEED;
                                                                        gx = px; gy = py;
                                                                        if (!los) {
                                                                            bfs_from((int)floor(px), (int)floor(py));
                                                                            next_cell(bfs_d, &gx, &gy);
                                                                        }
                                                                    } else {
                                                                        /* patrol: walk the shortest path to a random far-away spot, idle a moment, pick another */
                                                                        if (ent.chasing) { ent.chasing = 0; ent.has_wp = 0; ent.pause = 0; }   /* lost you: choose a fresh destination */
                                                                            speed = ENT_WANDER_SPEED;
                                                                            if (ent.pause > 0) { ent.pause -= dt; return; }
                                                                            if (!ent.has_wp) {
                                                                                pick_waypoint();
                                                                                if (!ent.has_wp) return;
                                                                            }
                                                                            gx = ent.wpx + 0.5; gy = ent.wpy + 0.5;
                                                                            if (fabs(ent.x - gx) < 0.1 && fabs(ent.y - gy) < 0.1) {          /* arrived */
                                                                                ent.has_wp = 0;
                                                                                ent.pause = ENT_PAUSE_MIN + (ENT_PAUSE_MAX - ENT_PAUSE_MIN) * rand() / (double)RAND_MAX;
                                                                                return;
                                                                            }
                                                                            next_cell(wp_d, &gx, &gy);                                       /* else heads for the next cell of the path */
                                                                    }

                                                                    double vx = gx - ent.x, vy = gy - ent.y;
                                                                    double len = sqrt(vx * vx + vy * vy), step = speed * dt;
                                                                    if (len > 1e-6) {
                                                                        if (step > len) step = len;
                                                                        double ox = ent.x, oy = ent.y;
                                                                        move_slide(&ent.x, &ent.y, vx / len * step, vy / len * step, ENT_RADIUS);
                                                                        if (!ent.chasing) {                                              /* wedged against something? pick a new destination */
                                                                            if (hypot(ent.x - ox, ent.y - oy) < step * 0.25) ent.stuck += dt; else ent.stuck = 0;
                                                                            if (ent.stuck > 1.5) { ent.has_wp = 0; ent.stuck = 0; }
                                                                        }
                                                                    }
                                                                }

                                                                /* ---------- entity sound ---------- */

                                                                #define SOUND_RANGE 8.0   /* inaudible at this distance (cells) or farther; full volume on top of it */

                                                                static ma_engine snd_engine;
                                                                static ma_sound snd_sound;
                                                                static int snd_ok = 0;

                                                                typedef struct { ma_sound voice[6]; int loaded[6]; } FxSound;
                                                                static FxSound fx_tick, fx_open, fx_ambient1, fx_ambient2;
                                                                static int fx_ok = 0;

                                                                static void sound_shutdown(void) {
                                                                    if (snd_ok) { snd_ok = 0; ma_sound_uninit(&snd_sound); }
                                                                }
                                                                static void fx_shutdown(void) {
                                                                    FxSound *all[] = {&fx_tick, &fx_open, &fx_ambient1, &fx_ambient2};
                                                                    for (size_t a = 0; a < sizeof all / sizeof all[0]; ++a)
                                                                        for (int i = 0; i < 6; ++i)
                                                                            if (all[a]->loaded[i]) ma_sound_uninit(&all[a]->voice[i]);
                                                                }
                                                                static void engine_shutdown(void) { ma_engine_uninit(&snd_engine); }

                                                                static void fx_load_one(FxSound *fx, const char *normal, const char *reverse) {
                                                                    for (int i = 0; i < 6; ++i) {
                                                                        const char *file = i < 3 ? normal : reverse;
                                                                        if (i >= 3 && access(reverse, R_OK) != 0) continue;
                                                                        if (ma_sound_init_from_file(&snd_engine, file,
                                                                            MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                                                            NULL, NULL, &fx->voice[i]) == MA_SUCCESS) {
                                                                            fx->loaded[i] = 1;
                                                                        ma_sound_set_looping(&fx->voice[i], MA_FALSE);
                                                                        ma_sound_set_pitch(&fx->voice[i], 0.85f);
                                                                            }
                                                                    }
                                                                }
                                                                static void fx_play(FxSound *fx) {
                                                                    const float volumes[3] = {1.0f, 0.22f, 0.10f};
                                                                    int reverse = (fx->loaded[3] || fx->loaded[4] || fx->loaded[5]) && (rand() & 1);
                                                                    int base = reverse ? 3 : 0, started = 0;
                                                                    for (int v = 0; v < 3; ++v) {
                                                                        int i = base + v;
                                                                        if (!fx->loaded[i]) continue;
                                                                        ma_sound_stop(&fx->voice[i]);
                                                                        ma_sound_seek_to_pcm_frame(&fx->voice[i], 0);
                                                                        ma_sound_set_pitch(&fx->voice[i], 0.85f);
                                                                        ma_sound_set_volume(&fx->voice[i], volumes[v]);
                                                                        if (ma_sound_start(&fx->voice[i]) == MA_SUCCESS) ++started;
                                                                    }
                                                                    if (!started && base != 0) {
                                                                        for (int v = 0; v < 3; ++v) if (fx->loaded[v]) {
                                                                            ma_sound_stop(&fx->voice[v]); ma_sound_seek_to_pcm_frame(&fx->voice[v], 0);
                                                                            ma_sound_set_pitch(&fx->voice[v], 0.85f); ma_sound_set_volume(&fx->voice[v], volumes[v]);
                                                                            ma_sound_start(&fx->voice[v]);
                                                                        }
                                                                    }
                                                                }
                                                                static void fx_init(void) {
                                                                    fx_load_one(&fx_tick, "assets/tick.mp3", "assets/tick_reverse.mp3");
                                                                    fx_load_one(&fx_open, "assets/open.mp3", "assets/open_reverse.mp3");
                                                                    fx_load_one(&fx_ambient1, "assets/sound1.mp3", "assets/sound1_reverse.mp3");
                                                                    fx_load_one(&fx_ambient2, "assets/sound2.mp3", "assets/sound2_reverse.mp3");
                                                                    fx_ok = 1;
                                                                    atexit(fx_shutdown);
                                                                }
                                                                static int sound_init(const char *path) {
                                                                    if (ma_sound_init_from_file(&snd_engine, path, MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                                                        NULL, NULL, &snd_sound) != MA_SUCCESS) return 0;
                                                                    ma_sound_set_looping(&snd_sound, MA_TRUE);
                                                                    ma_sound_set_volume(&snd_sound, 0.0f);
                                                                    ma_sound_start(&snd_sound);
                                                                    snd_ok = 1;
                                                                    atexit(sound_shutdown);
                                                                    return 1;
                                                                }

                                                                /* volume from the distance between player and entity: 1 at distance 0, 0 at SOUND_RANGE and beyond */
                                                                static void sound_update(double dist) {
                                                                    if (!snd_ok) return;
                                                                    double v = 1.0 - dist / SOUND_RANGE;
                                                                    if (v < 0.0) v = 0.0;
                                                                    if (v > 1.0) v = 1.0;
                                                                    ma_sound_set_volume(&snd_sound, (float)v);
                                                                }

                                                                static unsigned glitch_hash(unsigned a, unsigned b, unsigned c) {
                                                                    unsigned h = a * 2654435761u ^ (b + 0x9e3779b9u) * 40503u ^ (c + 77u) * 2246822519u;
                                                                    h ^= h >> 15; h *= 2246822519u; h ^= h >> 13; h *= 3266489917u; h ^= h >> 16;
                                                                    return h;
                                                                }

                                                                /* ---------- background music ---------- */

                                                                #define MUSIC_FILES   3       /* music1.mp3 .. music3.mp3 */
                                                                #define MUSIC_VOLUME  0.6f
                                                                #define MUSIC_FADE    1.0     /* seconds to fade out when the game ends */

                                                                static ma_sound music_snd;
                                                                static int music_ok = 0;        /* audio engine is up, music can be played */
                                                                static int music_playing = 0;   /* music_snd is initialised and playing */
                                                                static int music_atexit = 0;
                                                                static int music_last = -1;     /* index of the previous track, to avoid an immediate repeat */
                                                                static double music_next = 0;   /* game time (s) at which the next track may start */
                                                                static double music_fade = 1.0;

                                                                static void music_stop(void) {
                                                                    if (music_playing) { music_playing = 0; ma_sound_uninit(&music_snd); }
                                                                }

                                                                /* silence between two tracks: 30-50 s (MAZE_MUSIC_GAP="min max" overrides it, for testing) */
                                                                static double music_gap(void) {
                                                                    static double lo = -1, hi = -1;
                                                                    if (lo < 0) {
                                                                        lo = 30.0; hi = 50.0;
                                                                        const char *e = getenv("MAZE_MUSIC_GAP");
                                                                        if (e) { double a, b; if (sscanf(e, "%lf %lf", &a, &b) == 2 && a >= 0 && b >= a) { lo = a; hi = b; } }
                                                                    }
                                                                    return lo + (rand() % 1001) / 1000.0 * (hi - lo);
                                                                }

                                                                /* pick a random music file that exists (not the same one twice in a row if there is a choice) and play it */
                                                                static int music_start(void) {
                                                                    int cand[MUSIC_FILES], n = 0;
                                                                    char name[32];
                                                                    for (int k = 0; k < MUSIC_FILES; ++k) {
                                                                        snprintf(name, sizeof name, "assets/music%d.mp3", k + 1);
                                                                        if (access(name, R_OK) == 0) cand[n++] = k;
                                                                    }
                                                                    if (n == 0) return 0;
                                                                    int pick = cand[rand() % n];
                                                                    if (n > 1 && pick == music_last) {
                                                                        int j = 0;
                                                                        while (cand[j] != pick) ++j;
                                                                        pick = cand[(j + 1 + rand() % (n - 1)) % n];
                                                                    }
                                                                    snprintf(name, sizeof name, "assets/music%d.mp3", pick + 1);
                                                                    /* streamed, so a long track is not decoded into memory up front */
                                                                    if (ma_sound_init_from_file(&snd_engine, name, MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                                                        NULL, NULL, &music_snd) != MA_SUCCESS) return 0;
                                                                    ma_sound_set_looping(&music_snd, MA_FALSE);
                                                                    ma_sound_set_volume(&music_snd, MUSIC_VOLUME);
                                                                    if (ma_sound_start(&music_snd) != MA_SUCCESS) { ma_sound_uninit(&music_snd); return 0; }
                                                                    music_playing = 1;
                                                                    music_last = pick;
                                                                    music_fade = 1.0;
                                                                    if (!music_atexit) { music_atexit = 1; atexit(music_stop); }   /* runs before engine_shutdown */
                                                                        return 1;
                                                                }

                                                                /* call every frame. gt = seconds since the game started, active = still playing (not won / lost) */
                                                                static void music_update(double gt, double dt, int active) {
                                                                    if (!music_ok) return;
                                                                    if (!active) {                       /* game over / won: fade the current track out, start nothing new */
                                                                        if (music_playing) {
                                                                            music_fade -= dt / MUSIC_FADE;
                                                                            if (music_fade <= 0) music_stop();
                                                                            else ma_sound_set_volume(&music_snd, MUSIC_VOLUME * (float)music_fade);
                                                                        }
                                                                        return;
                                                                    }
                                                                    if (music_playing) {
                                                                        if (ma_sound_at_end(&music_snd)) { music_stop(); music_next = gt + music_gap(); }   /* track over: silence again */
                                                                    } else if (gt >= music_next) {
                                                                        if (!music_start()) music_next = gt + music_gap();   /* no file / error: try again later */
                                                                    }
                                                                }


                                                                /* ---------- terminal output encoder ---------- */

                                                                static char *emit_u(char *p, unsigned v) {
                                                                    if (v >= 100) { *p++ = (char)('0' + v / 100); v %= 100; *p++ = (char)('0' + v / 10); *p++ = (char)('0' + v % 10); }
                                                                    else if (v >= 10) { *p++ = (char)('0' + v / 10); *p++ = (char)('0' + v % 10); }
                                                                    else *p++ = (char)('0' + v);
                                                                    return p;
                                                                }
                                                                static int ndigits(unsigned v) { return v >= 100 ? 3 : (v >= 10 ? 2 : 1); }

                                                                typedef struct { unsigned fg, bg; int cx, cy; } TermState;   /* colours (0 = default) and cursor the terminal is known to have; cx == W: pending wrap */

                                                                /* switch the terminal to colours (nfg, nbg) using the shortest sequence */
                                                                static char *set_style(char *p, TermState *st, unsigned nfg, unsigned nbg) {
                                                                    if (nfg == st->fg && nbg == st->bg) return p;
                                                                    *p++ = 27; *p++ = '[';
                                                                    if ((nfg == 0 && st->fg != 0) || (nbg == 0 && st->bg != 0)) {      /* back to a default colour: reset, then set what is needed */
                                                                        *p++ = '0';
                                                                        if (nfg) { memcpy(p, ";38;5;", 6); p += 6; p = emit_u(p, nfg); }
                                                                        if (nbg) { memcpy(p, ";48;5;", 6); p += 6; p = emit_u(p, nbg); }
                                                                    } else {
                                                                        if (nfg != st->fg) { memcpy(p, "38;5;", 5); p += 5; p = emit_u(p, nfg); }
                                                                        if (nbg != st->bg) { if (nfg != st->fg) *p++ = ';'; memcpy(p, "48;5;", 5); p += 5; p = emit_u(p, nbg); }
                                                                    }
                                                                    *p++ = 'm';
                                                                    st->fg = nfg; st->bg = nbg;
                                                                    return p;
                                                                }

                                                                /* move the cursor to column x of row y with the shortest sequence */
                                                                static char *move_to(char *p, TermState *st, int x, int y, int W) {
                                                                    if (st->cy == y && st->cx == x) return p;
                                                                    *p++ = 27; *p++ = '[';
                                                                    if (st->cy == y && st->cx < x) {                              /* forward */
                                                                        if (x - st->cx > 1) p = emit_u(p, (unsigned)(x - st->cx));
                                                                        *p++ = 'C';
                                                                    } else if (st->cy == y) {                                     /* same row, to the left: back, or absolute column */
                                                                        int back = st->cx - x;
                                                                        if (st->cx < W && (back > 1 ? ndigits((unsigned)back) : 0) < (x > 0 ? ndigits((unsigned)x + 1) : 0)) {
                                                                            if (back > 1) p = emit_u(p, (unsigned)back);
                                                                            *p++ = 'D';
                                                                        } else {
                                                                            if (x > 0) p = emit_u(p, (unsigned)x + 1);
                                                                            *p++ = 'G';
                                                                        }
                                                                    } else {                                                      /* other row: absolute position */
                                                                        p = emit_u(p, (unsigned)y + 1);
                                                                        if (x > 0) { *p++ = ';'; p = emit_u(p, (unsigned)x + 1); }
                                                                        *p++ = 'H';
                                                                    }
                                                                    st->cx = x; st->cy = y;
                                                                    return p;
                                                                }

                                                                #define GAP_MERGE 4   /* unchanged cells between two changed ones are simply resent instead of moving the cursor */

                                                                /* strategy 1: left to right, changed cells (and short gaps between them) in order */
                                                                static char *seq_row(char *p, const uint32_t *a, const uint32_t *b, int W, int y, int all, TermState *st) {
                                                                    int x = 0;
                                                                    while (x < W) {
                                                                        if (!all && a[x] == b[x]) { x++; continue; }
                                                                        int last = x;
                                                                        for (int xx = x + 1; xx < W && xx - last <= GAP_MERGE + 1; xx++)
                                                                            if (all || a[xx] != b[xx]) last = xx;
                                                                            p = move_to(p, st, x, y, W);
                                                                        for (int i = x; i <= last; i++) {
                                                                            uint32_t k = a[i];
                                                                            unsigned ch = k & 255u, nfg = (k >> 8) & 255u, nbg = (k >> 16) & 255u;
                                                                            if (ch == ' ') nfg = (nbg == 0 && st->bg != 0) ? 0 : st->fg;      /* a space shows no foreground */
                                                                                p = set_style(p, st, nfg, nbg);
                                                                            *p++ = (char)ch;
                                                                        }
                                                                        st->cx = last + 1;
                                                                        x = last + 1;
                                                                    }
                                                                    return p;
                                                                }

                                                                /* strategy 2: set each colour once, then hop between the cells that use it. A cursor hop costs ~4 bytes where a
                                                                 * colour change costs 11, so this wins when neighbouring cells all have different colours (the stone texture).
                                                                 * Every cell is still written exactly once, so the result on screen is the same. Returns NULL if it does not apply. */
                                                                static char *grp_row(char *p, const uint32_t *a, const uint32_t *b, int W, int y, int all, TermState *st) {
                                                                    unsigned stf[64], stb[64];
                                                                    unsigned char sdc[64];                 /* 1 = foreground does not matter (only spaces use this style) */
                                                                    short head[64], tail[64], nxt[512];
                                                                    unsigned char pidx[512];
                                                                    int ns = 0;
                                                                    for (int x = 0; x < W; x++) {
                                                                        pidx[x] = 255;                                    /* 255 = not sent */
                                                                        if (!all && a[x] == b[x]) continue;
                                                                        uint32_t k = a[x];
                                                                        if ((k & 255u) == ' ') { pidx[x] = 254; continue; }    /* 254 = space, placed below */
                                                                            unsigned fg = (k >> 8) & 255u, bg = (k >> 16) & 255u;
                                                                            int s = 0;
                                                                            while (s < ns && !(stf[s] == fg && stb[s] == bg && !sdc[s])) s++;
                                                                            if (s == ns) { if (ns == 64) return NULL; stf[ns] = fg; stb[ns] = bg; sdc[ns] = 0; ns++; }
                                                                            pidx[x] = (unsigned char)s;
                                                                    }
                                                                    for (int x = 0; x < W; x++) {
                                                                        if (pidx[x] != 254) continue;
                                                                        unsigned bg = (a[x] >> 16) & 255u;
                                                                        int s = 0;
                                                                        while (s < ns && stb[s] != bg) s++;               /* a space can ride along with any style on the same background */
                                                                            if (s == ns) { if (ns == 64) return NULL; stf[ns] = 0; stb[ns] = bg; sdc[ns] = 1; ns++; }
                                                                            pidx[x] = (unsigned char)s;
                                                                    }
                                                                    for (int s = 0; s < ns; s++) head[s] = tail[s] = -1;
                                                                    for (int x = 0; x < W; x++) {
                                                                        int s = pidx[x];
                                                                        if (s >= 254) continue;
                                                                        nxt[x] = -1;
                                                                        if (head[s] < 0) head[s] = (short)x; else nxt[tail[s]] = (short)x;
                                                                        tail[s] = (short)x;
                                                                    }
                                                                    for (int s = 0; s < ns; s++) {
                                                                        unsigned nfg = stf[s], nbg = stb[s];
                                                                        if (sdc[s]) nfg = (nbg == 0 && st->bg != 0) ? 0 : st->fg;
                                                                        p = set_style(p, st, nfg, nbg);
                                                                        for (int x = head[s]; x >= 0; x = nxt[x]) {
                                                                            p = move_to(p, st, x, y, W);
                                                                            *p++ = (char)(a[x] & 255u);
                                                                            st->cx = x + 1;
                                                                        }
                                                                    }
                                                                    return p;
                                                                }

                                                                /* Turns a packed frame (glyph | fg << 8 | bg << 16) into terminal bytes.
                                                                 * Only cells that differ from `prev` are sent (every cell if `full`), plus row `force_row`, which is always
                                                                 * resent so anything the terminal may have lost heals within about a second. For every row both strategies
                                                                 * above are tried and the shorter one is used. On screen the result is identical to printing every cell with
                                                                 * its colours; only the number of bytes the terminal has to chew through is smaller. */
                                                                static size_t encode_frame(char *out, const uint32_t *cur, const uint32_t *prev, int W, int H,
                                                                                           int full, int force_row, unsigned *pfg, unsigned *pbg) {
                                                                    static char tmpA[20000], tmpB[20000];
                                                                    char *p = out;
                                                                    TermState st = { *pfg, *pbg, -1, -1 };
                                                                    if (full) { memcpy(p, "\x1b[0m", 4); p += 4; st.fg = st.bg = 0; }
                                                                    for (int y = 0; y < H; y++) {
                                                                        const uint32_t *a = cur + (size_t)y * W, *b = prev + (size_t)y * W;
                                                                        int all = full || y == force_row, nchg = W;
                                                                        if (!all) {
                                                                            nchg = 0;
                                                                            for (int x = 0; x < W; x++) nchg += a[x] != b[x];
                                                                            if (!nchg) continue;
                                                                        }
                                                                        TermState s1 = st, s2 = st;
                                                                        char *e1 = seq_row(tmpA, a, b, W, y, all, &s1);
                                                                        size_t n1 = (size_t)(e1 - tmpA);
                                                                        if (nchg >= 16) {
                                                                            char *e2 = grp_row(tmpB, a, b, W, y, all, &s2);
                                                                            if (e2 && (size_t)(e2 - tmpB) < n1) {
                                                                                memcpy(p, tmpB, (size_t)(e2 - tmpB)); p += e2 - tmpB; st = s2;
                                                                                continue;
                                                                            }
                                                                        }
                                                                        memcpy(p, tmpA, n1); p += n1; st = s1;
                                                                    }
                                                                    *pfg = st.fg; *pbg = st.bg;
                                                                    return (size_t)(p - out);
                                                                                           }


                                                                                           /* ---------- main ---------- */

                                                                                           int main(int argc, char **argv) {
                                                                                               int current_level = 1;
                                                                                               const char *path = "assets/mazel1.txt";
                                                                                               const char *sound_path = "assets/glitch.mp3";
                                                                                               int level_selected = 0, positional_count = 0;
                                                                                               for (int ai = 1; ai < argc; ai++) {
                                                                                                   if (!strcmp(argv[ai], "--level") && ai + 1 < argc) {
                                                                                                       current_level = atoi(argv[++ai]);
                                                                                                       if (current_level < 1 || current_level > 99) { fprintf(stderr, "Level must be 1..99\n"); return 2; }
                                                                                                       static char pathbuf[64];
                                                                                                       if (current_level <= 7)
                                                                                                           snprintf(pathbuf, sizeof pathbuf, "assets/mazel%d.txt", current_level);
                                                                                                       else
                                                                                                           pathbuf[0] = 0; /* signal: generate */
                                                                                                           path = pathbuf;
                                                                                                       level_selected = 1;
                                                                                                   } else if (argv[ai][0] == '-') {
                                                                                                       fprintf(stderr, "Unknown option: %s\nUsage: %s [maze_file] [sound_file] | --level 1..99\n", argv[ai], argv[0]);
                                                                                                       return 2;
                                                                                                   } else if (!level_selected && positional_count++ == 0) {
                                                                                                       path = argv[ai];
                                                                                                   } else sound_path = argv[ai];
                                                                                               }
                                                                                               if (level_selected) g_max_levels = 99; /* CLI: allow progression up to 99 */
                                                                                                   double px = 1.5, py = 1.5;
                                                                                               int loaded = 0;
                                                                                               if (current_level >= 8 || (path && path[0] == 0))
                                                                                                   loaded = generate_maze(&px, &py);
                                                                                               else
                                                                                                   loaded = load_maze(path, &px, &py);
                                                                                               if (!loaded) {
                                                                                                   fprintf(stderr, "Could not load/generate maze (level %d)\n", current_level);
                                                                                                   return 1;
                                                                                               }

                                                                                               /* random color code, placed on one random digit cell */
                                                                                               const char *seed_env = getenv("MAZE_SEED");
                                                                                               srand(seed_env ? (unsigned)atoi(seed_env) : (unsigned)time(NULL) ^ (unsigned)getpid());
                                                                                               for (int i = 0; i < 4; i++) code[i] = rand() % 8;
                                                                                               if (digN > 0) {
                                                                                                   int k = rand() % digN;
                                                                                                   codeX = digX[k];
                                                                                                   codeY = digY[k];
                                                                                                   build_texture();
                                                                                               }

                                                                                               /* start facing the most open direction */
                                                                                               double angle = 0, best = -1;
                                                                                               for (int i = 0; i < 16; i++) {
                                                                                                   double a = i * (2 * M_PI / 16);
                                                                                                   double d = cast_dist(px, py, a);
                                                                                                   if (d > best) { best = d; angle = a; }
                                                                                               }
                                                                                               const char *view = getenv("MAZE_VIEW");
                                                                                               if (view) sscanf(view, "%lf %lf %lf", &px, &py, &angle);

                                                                                               /* glitch entity: spawns on 'D' (or, without one, on the open cell farthest from the start) */
                                                                                               int noent = getenv("MAZE_NOENT") != NULL;
                                                                                               if (dX < 0) {
                                                                                                   double bd = -1;
                                                                                                   for (int y = 0; y < mapH; y++)
                                                                                                       for (int x = 0; x < mapW; x++)
                                                                                                           if (!is_wall(x, y)) {
                                                                                                               double d2 = (x + 0.5 - px) * (x + 0.5 - px) + (y + 0.5 - py) * (y + 0.5 - py);
                                                                                                               if (d2 > bd) { bd = d2; dX = x; dY = y; }
                                                                                                           }
                                                                                               }
                                                                                               ent.x = dX + 0.5; ent.y = dY + 0.5;
                                                                                               ent.chasing = 0; ent.track = 0; ent.has_wp = 0; ent.pause = 0; ent.stuck = 0;

                                                                                               const double FOV = 66.0 * M_PI / 180.0;
                                                                                               const double MOVE_SPEED = 3.0;   /* cells / sec */
                                                                                               const double TURN_SPEED = 2.2;   /* rad / sec  */
                                                                                               const double RADIUS = 0.22;      /* collision radius */
                                                                                               const double STAMINA_DRAIN = 15.0;  /* per second while sprinting (100 -> 0 in ~6.7 s) */
                                                                                               const double STAMINA_REGEN = 8.0 / 7.0;   /* per second otherwise (7x slower than before: 0 -> 25 in ~22 s, full in ~88 s) */
                                                                                               const double STAMINA_UNLOCK = 25.0; /* after hitting 0, sprint again only above this */
                                                                                               double time_limit = 900.0;
                                                                                               const char *te = getenv("MAZE_TIME");
                                                                                               if (te) time_limit = atof(te);
                                                                                               /* Legacy terminals do not report key-up events. Keep a key active long
                                                                                                *                                                                       enough to bridge their initial OS key-repeat delay. */
                                                                                               double HOLD = 0.65;
                                                                                               const char *hold_env = getenv("MAZE_HOLD");
                                                                                               if (hold_env) {
                                                                                                   double v = atof(hold_env);
                                                                                                   if (v >= 0.10 && v <= 1.50) HOLD = v;
                                                                                               }
                                                                                               /* 60 fps by default; MAZE_FPS=n (10..240) to change it */
                                                                                               int use_sync = 1;                 /* MAZE_SYNC=0 turns synchronized output off */
                                                                                               { const char *se = getenv("MAZE_SYNC"); if (se && atoi(se) == 0) use_sync = 0; }
                                                                                               double FRAME_TIME = 1.0 / 60.0;
                                                                                               const char *fps_env = getenv("MAZE_FPS");
                                                                                               if (fps_env) {
                                                                                                   double v = atof(fps_env);
                                                                                                   if (v >= 10.0 && v <= 240.0) FRAME_TIME = 1.0 / v;
                                                                                               }

                                                                                               /* shading ramps */
                                                                                               const char *wall_ramp = "@%#*+=-:.";          /* near -> far */
                                                                                               const int wall_n = (int)strlen(wall_ramp);
                                                                                               const char *floor_ramp = "#x=-:. ";           /* near -> far (bottom -> horizon) */
                                                                                               const int floor_n = (int)strlen(floor_ramp);

                                                                                               int interactive = isatty(STDIN_FILENO);
                                                                                               if (interactive && !getenv("MAZE_NOSOUND")) {
                                                                                                   if (ma_engine_init(NULL, &snd_engine) == MA_SUCCESS) {
                                                                                                       atexit(engine_shutdown);
                                                                                                       fx_init();
                                                                                                       music_ok = 1;
                                                                                                       if (!noent) sound_init(sound_path);
                                                                                                   }
                                                                                               }
                                                                                               enter_raw();
                                                                                               run_intro(interactive);

                                                                                               /* ---------- main menu (two stages: title+play → difficulty select) ---------- */
                                                                                               {
                                                                                                   /* load multi-line ASCII art from a file; returns number of lines (0 on failure) */
                                                                                                   #define MENU_MAX_LINES 48
                                                                                                   #define MENU_MAX_COLS  120
                                                                                                   typedef struct {
                                                                                                       char lines[MENU_MAX_LINES][MENU_MAX_COLS];
                                                                                                       int nlines;
                                                                                                   } Art;
                                                                                                   /* nested helpers (GCC) */
                                                                                                   auto int load_art(const char *path, Art *a) {
                                                                                                       a->nlines = 0;
                                                                                                       FILE *f = fopen(path, "r");
                                                                                                       if (!f) return 0;
                                                                                                       char buf[MENU_MAX_COLS + 8];
                                                                                                       while (a->nlines < MENU_MAX_LINES && fgets(buf, sizeof buf, f)) {
                                                                                                           size_t n = strlen(buf);
                                                                                                           while (n && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = 0;
                                                                                                           if (n >= MENU_MAX_COLS) n = MENU_MAX_COLS - 1;
                                                                                                           memcpy(a->lines[a->nlines], buf, n);
                                                                                                           a->lines[a->nlines][n] = 0;
                                                                                                           a->nlines++;
                                                                                                       }
                                                                                                       fclose(f);
                                                                                                       return a->nlines;
                                                                                                   }
                                                                                                   auto void draw_art_block(Cell *scr, int W, int rows, const Art *a, int y0,
                                                                                                                            unsigned char fg, unsigned char bg, int selected, int blink) {
                                                                                                       if (a->nlines <= 0) return;
                                                                                                       int maxw = 0;
                                                                                                       for (int i = 0; i < a->nlines; i++) {
                                                                                                           int w = (int)strlen(a->lines[i]);
                                                                                                           if (w > maxw) maxw = w;
                                                                                                       }
                                                                                                       int x0 = (W - maxw) / 2; if (x0 < 0) x0 = 0;
                                                                                                       unsigned char ofg = selected ? (blink ? 46 : 22) : fg;
                                                                                                       unsigned char obg = selected ? (blink ? 22 : 16) : bg;
                                                                                                       for (int i = 0; i < a->nlines; i++) {
                                                                                                           const char *s = a->lines[i];
                                                                                                           int y = y0 + i;
                                                                                                           if (y < 0 || y >= rows) continue;
                                                                                                           for (int x = 0; s[x]; x++)
                                                                                                               if (s[x] != ' ' || selected)
                                                                                                                   put_cell(scr, W, rows, x0 + x, y, s[x], ofg, obg);
                                                                                                       }
                                                                                                                            }

                                                                                                                            Art logo = {0}, play = {0};
                                                                                                                            Art diffs[4] = {0};
                                                                                                                            load_art("assets/logo.txt", &logo);
                                                                                                                            load_art("assets/play.txt", &play);
                                                                                                                            load_art("assets/hard.txt", &diffs[0]);
                                                                                                                            load_art("assets/extreme.txt", &diffs[1]);
                                                                                                                            load_art("assets/impossible.txt", &diffs[2]);
                                                                                                                            load_art("assets/infinite.txt", &diffs[3]);
                                                                                                                            /* fallbacks if files are missing */
                                                                                                                            if (logo.nlines == 0) {
                                                                                                                                for (int i = 0; i < 6; i++) {
                                                                                                                                    strncpy(logo.lines[i], DEPTH_LOGO[i], MENU_MAX_COLS - 1);
                                                                                                                                    logo.lines[i][MENU_MAX_COLS - 1] = 0;
                                                                                                                                }
                                                                                                                                logo.nlines = 6;
                                                                                                                            }
                                                                                                                            if (play.nlines == 0) {
                                                                                                                                strcpy(play.lines[0], "  [  PLAY  ]  ");
                                                                                                                                play.nlines = 1;
                                                                                                                            }
                                                                                                                            const char *fallback_diff[] = { "HARD", "EXTREME", "IMPOSSIBLE", "INFINITE" };
                                                                                                                            for (int i = 0; i < 4; i++) if (diffs[i].nlines == 0) {
                                                                                                                                strcpy(diffs[i].lines[0], fallback_diff[i]);
                                                                                                                                diffs[i].nlines = 1;
                                                                                                                            }

                                                                                                                            int stage = 0;          /* 0 = title + play button, 1 = difficulty select */
                                                                                                                            int menu_sel = 0;       /* on stage 1 starts at HARD (index 0) */
                                                                                                                            int menu_running = 1;

                                                                                                                            /* music1 looping for the whole menu */
                                                                                                                            if (music_ok) {
                                                                                                                                if (ma_sound_init_from_file(&snd_engine, "assets/music1.mp3",
                                                                                                                                    MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_NO_SPATIALIZATION,
                                                                                                                                    NULL, NULL, &music_snd) == MA_SUCCESS) {
                                                                                                                                    ma_sound_set_looping(&music_snd, MA_TRUE);
                                                                                                                                ma_sound_set_volume(&music_snd, MUSIC_VOLUME);
                                                                                                                                ma_sound_start(&music_snd);
                                                                                                                                music_playing = 1;
                                                                                                                                music_last = 0;
                                                                                                                                if (!music_atexit) { music_atexit = 1; atexit(music_stop); }
                                                                                                                                    }
                                                                                                                            }

                                                                                                                            Cell *mscreen = NULL;
                                                                                                                            size_t mcap = 0;
                                                                                                                            int mW = 0, mH = 0;
                                                                                                                            unsigned char inb[128];
                                                                                                                            int inl = 0;

                                                                                                                            while (menu_running && interactive) {
                                                                                                                                double now = now_sec();
                                                                                                                                int W, H; term_size(&W, &H);
                                                                                                                                if (W > 500) W = 500; if (H > 200) H = 200; if (H < 10) H = 10;
                                                                                                                                int rows = H - 1;
                                                                                                                                size_t pix = (size_t)W * rows;
                                                                                                                                if (W != mW || rows != mH) {
                                                                                                                                    Cell *ns = realloc(mscreen, pix * sizeof(Cell));
                                                                                                                                    if (!ns) break;
                                                                                                                                    mscreen = ns; mcap = pix; mW = W; mH = rows;
                                                                                                                                }
                                                                                                                                for (size_t i = 0; i < pix; i++) {
                                                                                                                                    mscreen[i].c = ' '; mscreen[i].fg = 0; mscreen[i].bg = 16;
                                                                                                                                    mscreen[i].tag = 0; mscreen[i].slot = 0;
                                                                                                                                }

                                                                                                                                int blink = ((int)(now * 3.0)) & 1;

                                                                                                                                if (stage == 0) {
                                                                                                                                    /* Stage 0: logo + play button */
                                                                                                                                    int y = 1;
                                                                                                                                    draw_art_block(mscreen, W, rows, &logo, y, 250, 16, 0, 0);
                                                                                                                                    y += logo.nlines + 2;
                                                                                                                                    draw_art_block(mscreen, W, rows, &play, y, 245, 16, 1, blink); /* always selected */
                                                                                                                                    draw_text(mscreen, W, rows, (W > 40 ? (W - 36) / 2 : 0), rows - 2,
                                                                                                                                              "E / Space = Play     X = Quit", 240, 16);
                                                                                                                                } else {
                                                                                                                                    /* Stage 1: four difficulty arts, starting on HARD */
                                                                                                                                    int total_h = 0;
                                                                                                                                    for (int i = 0; i < 4; i++) total_h += diffs[i].nlines + 1;
                                                                                                                                    int y = (rows - total_h) / 2; if (y < 1) y = 1;
                                                                                                                                    for (int i = 0; i < 4; i++) {
                                                                                                                                        draw_art_block(mscreen, W, rows, &diffs[i], y,
                                                                                                                                                       245, 16, i == menu_sel, blink);
                                                                                                                                        y += diffs[i].nlines + 1;
                                                                                                                                    }
                                                                                                                                    draw_text(mscreen, W, rows, (W > 50 ? (W - 48) / 2 : 0), rows - 2,
                                                                                                                                              "Up/Down or Z/S   E/Space = Select   X = Quit", 240, 16);
                                                                                                                                }

                                                                                                                                /* full redraw */
                                                                                                                                printf("\x1b[H\x1b[0m");
                                                                                                                                for (int y = 0; y < rows; y++) {
                                                                                                                                    for (int x = 0; x < W; x++) {
                                                                                                                                        Cell *c = &mscreen[(size_t)y * W + x];
                                                                                                                                        if (c->fg || c->bg)
                                                                                                                                            printf("\x1b[38;5;%um\x1b[48;5;%um%c", c->fg, c->bg, c->c ? c->c : ' ');
                                                                                                                                        else
                                                                                                                                            putchar(c->c ? c->c : ' ');
                                                                                                                                    }
                                                                                                                                    printf("\x1b[0m\n");
                                                                                                                                }
                                                                                                                                fflush(stdout);

                                                                                                                                /* input */
                                                                                                                                ssize_t n = read(STDIN_FILENO, inb + inl, sizeof inb - inl);
                                                                                                                                if (n > 0) inl += (int)n;
                                                                                                                                int i = 0;
                                                                                                                                while (i < inl) {
                                                                                                                                    unsigned char ch = inb[i];
                                                                                                                                    if (ch == 0x1b) {
                                                                                                                                        if (i + 1 >= inl) { i++; continue; }
                                                                                                                                        if (inb[i + 1] == '[') {
                                                                                                                                            int j = i + 2;
                                                                                                                                            while (j < inl && !(inb[j] >= 0x40 && inb[j] <= 0x7e)) j++;
                                                                                                                                            if (j >= inl) break;
                                                                                                                                            if (stage == 1) {
                                                                                                                                                if (inb[j] == 'A') menu_sel = (menu_sel - 1 + 4) % 4;
                                                                                                                                                else if (inb[j] == 'B') menu_sel = (menu_sel + 1) % 4;
                                                                                                                                            }
                                                                                                                                            if (inb[j] == 'u') {
                                                                                                                                                char p[64]; int plen = j - (i + 2); if (plen > 63) plen = 63;
                                                                                                                                                memcpy(p, inb + i + 2, plen); p[plen] = 0;
                                                                                                                                                long code = strtol(p, NULL, 10);
                                                                                                                                                long event = 1;
                                                                                                                                                char *semi = strchr(p, ';');
                                                                                                                                                if (semi) { char *colon = strchr(semi + 1, ':'); if (colon) event = strtol(colon + 1, NULL, 10); }
                                                                                                                                                if (event == 1) {
                                                                                                                                                    if (stage == 1) {
                                                                                                                                                        if (code == 'z' || code == 'Z' || code == 57416) menu_sel = (menu_sel - 1 + 4) % 4;
                                                                                                                                                        else if (code == 's' || code == 'S' || code == 57417) menu_sel = (menu_sel + 1) % 4;
                                                                                                                                                    }
                                                                                                                                                    if (code == 'e' || code == 'E' || code == 32) {
                                                                                                                                                        if (stage == 0) { stage = 1; menu_sel = 0; }
                                                                                                                                                        else menu_running = 0;
                                                                                                                                                    } else if (code == 'x' || code == 'X' || code == 27) {
                                                                                                                                                        restore_terminal(); _exit(0);
                                                                                                                                                    }
                                                                                                                                                }
                                                                                                                                            }
                                                                                                                                            i = j + 1; continue;
                                                                                                                                        }
                                                                                                                                        i++; continue;
                                                                                                                                    }
                                                                                                                                    switch (ch | 0x20) {
                                                                                                                                        case 'z': if (stage == 1) menu_sel = (menu_sel - 1 + 4) % 4; break;
                                                                                                                                        case 's': if (stage == 1) menu_sel = (menu_sel + 1) % 4; break;
                                                                                                                                        case 'e': case ' ':
                                                                                                                                            if (stage == 0) { stage = 1; menu_sel = 0; }
                                                                                                                                            else menu_running = 0;
                                                                                                                                            break;
                                                                                                                                        case 'x': restore_terminal(); _exit(0);
                                                                                                                                        default: break;
                                                                                                                                    }
                                                                                                                                    i++;
                                                                                                                                }
                                                                                                                                if (i > 0 && i <= inl) { memmove(inb, inb + i, inl - i); inl -= i; }
                                                                                                                                usleep(30000);
                                                                                                                            }
                                                                                                                            free(mscreen);
                                                                                                                            if (music_playing) music_stop();
                                                                                                                            music_next = music_gap();
                                                                                                   /* difficulty → how many levels must be cleared in a row
                                                                                                    * 0=HARD→4, 1=EXTREME→6, 2=IMPOSSIBLE→7, 3=INFINITE→99 */
                                                                                                   if (menu_sel == 0) g_max_levels = 4;
                                                                                                   else if (menu_sel == 1) g_max_levels = 6;
                                                                                                   else if (menu_sel == 2) g_max_levels = 7;
                                                                                                   else g_max_levels = 99; /* Infinite */
                                                                                               }

                                                                                               enum { K_FWD, K_BACK, K_LEFT, K_RIGHT, K_TL, K_TR, K_SPRINT, K_N };
                                                                                               double held[K_N] = {0};   /* key counts as held while now < held[k] */
                                                                                               int kitty = 0;            /* 1 once the terminal sends kitty press/release events */
                                                                                               const double FOREVER = 1e18;
                                                                                               const double SPRINT_MULT = 1.8;
                                                                                               unsigned char inbuf[256];
                                                                                               int inlen = 0;
                                                                                               int show_map = 1;
                                                                                               double last = now_sec();
                                                                                               double game_start = last;
                                                                                               double stamina = 100.0;
                                                                                               int sprint_locked = 0;
                                                                                               int lost = 0, won = 0;
                                                                                               double won_at = 0.0;
                                                                                               int click_pending = 0, click_x = 0, click_y = 0, act_pending = 0;
                                                                                               if (wX < 0) solved = 1;   /* no input panel in this maze: exit is open from the start */
                                                                                                   double time_left = time_limit;
                                                                                               int last_tick_second = (int)ceil(time_left);
                                                                                               double next_ambient_sound = 30.0 + (rand() % 20001) / 1000.0;
                                                                                               music_next = music_gap();
                                                                                               int running = 1;
                                                                                               Cell *screen = NULL;
                                                                                               double *zbuf = NULL;
                                                                                               unsigned char *edge = NULL;
                                                                                               char *out = NULL;
                                                                                               size_t screen_cap = 0;
                                                                                               int render_w = 0, render_rows = 0;
                                                                                               double fps_window_start = last;
                                                                                               int fps_frames = 0, fps_display = 0;
                                                                                               uint32_t *kcur = NULL, *kprev = NULL;   /* packed frames: this one / the one on the terminal */
                                                                                               int prev_valid = 0, need_clear = 0;
                                                                                               unsigned long frame_no = 0;
                                                                                               unsigned tfg = 0, tbg = 0;              /* colours the terminal is currently set to (0 = default) */
                                                                                               double next_frame = now_sec();

                                                                                               while (running) {
                                                                                                   double t = now_sec();
                                                                                                   double dt = t - last;
                                                                                                   last = t;
                                                                                                   if (dt > 0.1) dt = 0.1;

                                                                                                   /* Winning a level starts the next one after a short interstitial, up to g_max_levels. */
                                                                                                   if (won && current_level < g_max_levels && won_at > 0.0 && t - won_at >= 2.5) {
                                                                                                       int next_level = current_level + 1;
                                                                                                       wX = wY = exitX = exitY = dX = dY = codeX = codeY = -1;
                                                                                                       digN = 0; solved = 0;
                                                                                                       for (int gi = 0; gi < 4; gi++) guess[gi] = -1;
                                                                                                       px = py = 1.5;
                                                                                                       int ok = 0;
                                                                                                       if (next_level >= 8)
                                                                                                           ok = generate_maze(&px, &py);
                                                                                                       else {
                                                                                                           static char next_path_buf[64];
                                                                                                           snprintf(next_path_buf, sizeof next_path_buf, "assets/mazel%d.txt", next_level);
                                                                                                           ok = load_maze(next_path_buf, &px, &py);
                                                                                                       }
                                                                                                       if (!ok) {
                                                                                                           fprintf(stderr, "\nCould not load/generate level %d\n", next_level);
                                                                                                           running = 0;
                                                                                                       } else {
                                                                                                           current_level = next_level;
                                                                                                           for (int gi = 0; gi < 4; gi++) code[gi] = rand() % 8;
                                                                                                           if (digN > 0) { int k = rand() % digN; codeX = digX[k]; codeY = digY[k]; build_texture(); }
                                                                                                           best = -1.0; angle = 0.0;
                                                                                                           for (int ai = 0; ai < 16; ai++) { double a = ai * (2 * M_PI / 16); double d = cast_dist(px, py, a); if (d > best) { best = d; angle = a; } }
                                                                                                           if (dX < 0) { double bd = -1.0; for (int yy = 0; yy < mapH; yy++) for (int xx = 0; xx < mapW; xx++) if (!is_wall(xx, yy)) { double d2 = (xx + 0.5 - px) * (xx + 0.5 - px) + (yy + 0.5 - py) * (yy + 0.5 - py); if (d2 > bd) { bd = d2; dX = xx; dY = yy; } } }
                                                                                                           ent.x = dX + 0.5; ent.y = dY + 0.5; ent.chasing = 0; ent.track = 0; ent.has_wp = 0; ent.pause = 0; ent.stuck = 0;
                                                                                                           solved = (wX < 0); lost = won = 0; won_at = 0.0; time_left = time_limit; stamina = 100.0; sprint_locked = 0;
                                                                                                           game_start = last = t; next_ambient_sound = 30.0 + (rand() % 20001) / 1000.0; music_next = music_gap();
                                                                                                           memset(held, 0, sizeof held); click_pending = act_pending = 0; prev_valid = 0; need_clear = 1;
                                                                                                           if (fx_ok) fx_play(&fx_open);
                                                                                                       }
                                                                                                   }

                                                                                                   /* ----- input ----- */
                                                                                                   if (interactive) {
                                                                                                       ssize_t n = read(STDIN_FILENO, inbuf + inlen, sizeof inbuf - inlen);
                                                                                                       if (n > 0) inlen += (int)n;
                                                                                                       int i = 0;
                                                                                                       while (i < inlen) {
                                                                                                           unsigned char ch = inbuf[i];
                                                                                                           if (ch == 0x1b) {
                                                                                                               if (i + 1 >= inlen) { running = 0; i++; continue; }   /* lone ESC = quit */
                                                                                                                   if (inbuf[i + 1] == '[') {
                                                                                                                       int j = i + 2;
                                                                                                                       while (j < inlen && !(inbuf[j] >= 0x40 && inbuf[j] <= 0x7e)) j++;
                                                                                                                       if (j >= inlen) break;                            /* incomplete: wait */
                                                                                                                           if (inbuf[j] == 'M' && inbuf[i + 2] == '<') {
                                                                                                                               /* SGR mouse press: CSI < b ; x ; y M */
                                                                                                                               char pm[48];
                                                                                                                               int pl = j - (i + 3);
                                                                                                                               if (pl < 0) pl = 0;
                                                                                                                               if (pl > 47) pl = 47;
                                                                                                                               memcpy(pm, inbuf + i + 3, pl);
                                                                                                                               pm[pl] = 0;
                                                                                                                               int mb = 0, mcx = 0, mcy = 0;
                                                                                                                               if (sscanf(pm, "%d;%d;%d", &mb, &mcx, &mcy) == 3 && (mb & (3 | 32 | 64)) == 0) {
                                                                                                                                   click_pending = 1; click_x = mcx - 1; click_y = mcy - 1;
                                                                                                                               }
                                                                                                                           }
                                                                                                                           if (inbuf[j] == 'u') {
                                                                                                                               /* kitty protocol: CSI code[:..] ; mods[:event] u */
                                                                                                                               char p[64];
                                                                                                                               int plen = j - (i + 2);
                                                                                                                               if (plen > 63) plen = 63;
                                                                                                                               memcpy(p, inbuf + i + 2, plen);
                                                                                                                               p[plen] = 0;
                                                                                                                               long code = strtol(p, NULL, 10);
                                                                                                                               long mods = 1, event = 1;
                                                                                                                               char *semi = strchr(p, ';');
                                                                                                                               if (semi) {
                                                                                                                                   mods = strtol(semi + 1, NULL, 10);
                                                                                                                                   char *colon = strchr(semi + 1, ':');
                                                                                                                                   if (colon) event = strtol(colon + 1, NULL, 10);
                                                                                                                               }
                                                                                                                               if (mods < 1) mods = 1;
                                                                                                                               if (event < 1) event = 1;
                                                                                                                               int shift = (int)((mods - 1) & 1), ctrl = (int)((mods - 1) & 4);
                                                                                                                               int down = event != 3;
                                                                                                                               kitty = 1;
                                                                                                                               if (code == 57441 || code == 57447) {        /* Shift key itself */
                                                                                                                                   held[K_SPRINT] = down ? FOREVER : 0;
                                                                                                                               } else {
                                                                                                                                   if (down) held[K_SPRINT] = shift ? FOREVER : 0;
                                                                                                                                   int lc = (code >= 'A' && code <= 'Z') ? (int)code + 32 : (int)code;
                                                                                                                                   switch (lc) {
                                                                                                                                       case 'z': held[K_FWD]   = down ? FOREVER : 0; break;
                                                                                                                                       case 's': held[K_BACK]  = down ? FOREVER : 0; break;
                                                                                                                                       case 'q': held[K_LEFT]  = down ? FOREVER : 0; break;
                                                                                                                                       case 'd': held[K_RIGHT] = down ? FOREVER : 0; break;
                                                                                                                                       case 'k': held[K_TL]    = down ? FOREVER : 0; break;
                                                                                                                                       case 'l': held[K_TR]    = down ? FOREVER : 0; break;
                                                                                                                                       case 'm': if (event == 1) show_map = !show_map; break;
                                                                                                                                       case 'x': if (event == 1) running = 0; break;
                                                                                                                                       case 'e': case 32: if (event == 1) act_pending = 1; break;
                                                                                                                                       case 27:  if (event == 1) running = 0; break;
                                                                                                                                       case 'c': if (ctrl && event == 1) running = 0; break;
                                                                                                                                       default: break;
                                                                                                                                   }
                                                                                                                               }
                                                                                                                           }
                                                                                                                           i = j + 1;
                                                                                                                           continue;
                                                                                                                   }
                                                                                                                   i++;
                                                                                                                   continue;
                                                                                                           }
                                                                                                           /* legacy terminals: plain characters, uppercase = Shift held */
                                                                                                           double until = t + HOLD;
                                                                                                           int up = (ch >= 'A' && ch <= 'Z');
                                                                                                           switch (ch | 0x20) {
                                                                                                               case 'z': held[K_FWD]   = until; if (up) held[K_SPRINT] = until; break;
                                                                                                               case 's': held[K_BACK]  = until; if (up) held[K_SPRINT] = until; break;
                                                                                                               case 'q': held[K_LEFT]  = until; if (up) held[K_SPRINT] = until; break;
                                                                                                               case 'd': held[K_RIGHT] = until; if (up) held[K_SPRINT] = until; break;
                                                                                                               case 'k': held[K_TL]    = until; break;
                                                                                                               case 'l': held[K_TR]    = until; break;
                                                                                                               case 'm': show_map = !show_map; break;
                                                                                                               case 'x': running = 0; break;
                                                                                                               case 'e': case ' ': act_pending = 1; break;
                                                                                                               default: break;
                                                                                                           }
                                                                                                           i++;
                                                                                                       }
                                                                                                       if (i > 0 && i <= inlen) {
                                                                                                           memmove(inbuf, inbuf + i, inlen - i);
                                                                                                           inlen -= i;
                                                                                                       }
                                                                                                       (void)kitty;
                                                                                                   }

                                                                                                   /* ----- timer ----- */
                                                                                                   if (!won) time_left = time_limit - (t - game_start);
                                                                                                   if (fx_ok && !won && !lost) {
                                                                                                       int shown_second = (int)ceil(time_left);
                                                                                                       if (shown_second < last_tick_second && shown_second > 0) fx_play(&fx_tick);
                                                                                                       last_tick_second = shown_second;
                                                                                                       if (t - game_start >= next_ambient_sound) {
                                                                                                           fx_play((rand() & 1) ? &fx_ambient1 : &fx_ambient2);
                                                                                                           next_ambient_sound = (t - game_start) + 30.0 + (rand() % 20001) / 1000.0;
                                                                                                       }
                                                                                                   }
                                                                                                   if (!won && time_left <= 0) { time_left = 0; lost = 1; }
                                                                                                   music_update(t - game_start, dt, !won && !lost);
                                                                                                   if (lost || won) for (int k = 0; k < K_N; k++) held[k] = 0;   /* game over: no more moving */

                                                                                                       /* ----- update ----- */
                                                                                                       if (t < held[K_TL]) angle -= TURN_SPEED * dt;
                                                                                                       if (t < held[K_TR]) angle += TURN_SPEED * dt;

                                                                                                       double fx = cos(angle), fy = sin(angle);
                                                                                                   double mx = 0, my = 0;
                                                                                                   if (t < held[K_FWD])   { mx += fx;  my += fy; }
                                                                                                   if (t < held[K_BACK])  { mx -= fx;  my -= fy; }
                                                                                                   if (t < held[K_LEFT])  { mx += fy;  my -= fx; }   /* strafe left  */
                                                                                                       if (t < held[K_RIGHT]) { mx -= fy;  my += fx; }   /* strafe right */
                                                                                                           double len = sqrt(mx * mx + my * my);

                                                                                                           /* stamina: sprinting drains it, otherwise it regenerates slowly */
                                                                                                           if (sprint_locked && stamina > STAMINA_UNLOCK) sprint_locked = 0;
                                                                                                           int sprinting = (t < held[K_SPRINT]) && !sprint_locked && stamina > 0 && len > 0;
                                                                                                   if (sprinting) {
                                                                                                       stamina -= STAMINA_DRAIN * dt;
                                                                                                       if (stamina <= 0) { stamina = 0; sprint_locked = 1; }   /* exhausted */
                                                                                                   } else {
                                                                                                       stamina += STAMINA_REGEN * dt;
                                                                                                       if (stamina > 100) stamina = 100;
                                                                                                   }
                                                                                                   double speed = MOVE_SPEED * (sprinting ? SPRINT_MULT : 1.0);

                                                                                                   if (len > 0) {
                                                                                                       mx = mx / len * speed * dt;
                                                                                                       my = my / len * speed * dt;
                                                                                                       /* slide along walls: test each axis separately */
                                                                                                       double nx = px + mx;
                                                                                                       if (!is_wall((int)floor(nx + (mx > 0 ? RADIUS : -RADIUS)), (int)floor(py - RADIUS)) &&
                                                                                                           !is_wall((int)floor(nx + (mx > 0 ? RADIUS : -RADIUS)), (int)floor(py + RADIUS)))
                                                                                                           px = nx;
                                                                                                       double ny = py + my;
                                                                                                       if (!is_wall((int)floor(px - RADIUS), (int)floor(ny + (my > 0 ? RADIUS : -RADIUS))) &&
                                                                                                           !is_wall((int)floor(px + RADIUS), (int)floor(ny + (my > 0 ? RADIUS : -RADIUS))))
                                                                                                           py = ny;
                                                                                                   }

                                                                                                   /* ----- glitch entity: wander / chase, and crash the game if it catches you ----- */
                                                                                                   if (!noent && !won && !lost) {
                                                                                                       entity_update(dt, px, py);
                                                                                                       if (hypot(ent.x - px, ent.y - py) < ENT_KILL_DIST) exit(0);   /* "crash": just close */
                                                                                                           sound_update(hypot(ent.x - px, ent.y - py));
                                                                                                   } else if (snd_ok) {
                                                                                                       sound_update(SOUND_RANGE);   /* game over / won: silence */
                                                                                                   }

                                                                                                   /* ----- reach the open exit? ----- */
                                                                                                   if (solved && !won && !lost && exitX >= 0) {
                                                                                                       double ex = px < exitX ? exitX - px : (px > exitX + 1 ? px - exitX - 1 : 0);
                                                                                                       double ey = py < exitY ? exitY - py : (py > exitY + 1 ? py - exitY - 1 : 0);
                                                                                                       if (sqrt(ex * ex + ey * ey) < RADIUS + 0.2) { won = 1; won_at = t; }
                                                                                                   }

                                                                                                   /* ----- render ----- */
                                                                                                   int W, H;
                                                                                                   term_size(&W, &H);
                                                                                                   if (W > 500) W = 500;
                                                                                                   if (H > 200) H = 200;
                                                                                                   if (H < 4) H = 4;
                                                                                                   int rows = H - 1; /* last row = status line */

                                                                                                   size_t pixels = (size_t)W * rows;
                                                                                                   if (W != render_w || rows != render_rows) {
                                                                                                       Cell *ns = realloc(screen, pixels * sizeof(Cell));
                                                                                                       double *nz = realloc(zbuf, (size_t)W * sizeof(double));
                                                                                                       unsigned char *ne = realloc(edge, pixels);
                                                                                                       size_t need_out = (size_t)W * H * 32 + 1024;
                                                                                                       char *no = realloc(out, need_out);
                                                                                                       uint32_t *nk1 = malloc((size_t)W * H * sizeof(uint32_t));
                                                                                                       uint32_t *nk2 = malloc((size_t)W * H * sizeof(uint32_t));
                                                                                                       if (!ns || !nz || !ne || !no || !nk1 || !nk2) {
                                                                                                           free(ns ? ns : screen); free(nz ? nz : zbuf);
                                                                                                           free(ne ? ne : edge); free(no ? no : out);
                                                                                                           free(nk1); free(nk2);
                                                                                                           screen = NULL; zbuf = NULL; edge = NULL; out = NULL;
                                                                                                           break;
                                                                                                       }
                                                                                                       screen = ns; zbuf = nz; edge = ne; out = no;
                                                                                                       free(kcur); free(kprev);
                                                                                                       kcur = nk1; kprev = nk2;
                                                                                                       prev_valid = 0;                    /* new size: repaint everything */
                                                                                                       need_clear = (render_w != 0);      /* and wipe leftovers of the old size */
                                                                                                       screen_cap = pixels;
                                                                                                       render_w = W; render_rows = rows;
                                                                                                   }
                                                                                                   memset(screen, 0, screen_cap * sizeof(Cell));

                                                                                                   build_input_texture(t);
                                                                                                   double dirx = cos(angle), diry = sin(angle);
                                                                                                   double planeLen = tan(FOV / 2.0);
                                                                                                   double plx = -diry * planeLen, ply = dirx * planeLen;

                                                                                                   for (int x = 0; x < W; x++) {
                                                                                                       double cam = 2.0 * x / (double)W - 1.0;
                                                                                                       double rdx = dirx + plx * cam;
                                                                                                       double rdy = diry + ply * cam;

                                                                                                       int mapX = (int)floor(px), mapY = (int)floor(py);
                                                                                                       double ddx = rdx == 0 ? 1e30 : fabs(1.0 / rdx);
                                                                                                       double ddy = rdy == 0 ? 1e30 : fabs(1.0 / rdy);
                                                                                                       int stepX, stepY;
                                                                                                       double sideX, sideY;
                                                                                                       if (rdx < 0) { stepX = -1; sideX = (px - mapX) * ddx; }
                                                                                                       else         { stepX = 1;  sideX = (mapX + 1.0 - px) * ddx; }
                                                                                                       if (rdy < 0) { stepY = -1; sideY = (py - mapY) * ddy; }
                                                                                                       else         { stepY = 1;  sideY = (mapY + 1.0 - py) * ddy; }

                                                                                                       int side = 0, hit = 0, guard = 0;
                                                                                                       while (!hit && guard++ < 512) {
                                                                                                           if (sideX < sideY) { sideX += ddx; mapX += stepX; side = 0; }
                                                                                                           else               { sideY += ddy; mapY += stepY; side = 1; }
                                                                                                           if (is_wall(mapX, mapY)) hit = 1;
                                                                                                       }
                                                                                                       double dist = side == 0 ? sideX - ddx : sideY - ddy;
                                                                                                       if (dist < 0.05) dist = 0.05;
                                                                                                       zbuf[x] = dist;

                                                                                                       int lineH = (int)(rows / dist);
                                                                                                       int top = rows / 2 - lineH / 2;
                                                                                                       int bot = rows / 2 + lineH / 2;

                                                                                                       /* Wall coordinates are shared by the procedural stone texture
                                                                                                        *                                                                               and the special wall panels. */
                                                                                                       double wallX = side == 0 ? py + dist * rdy : px + dist * rdx;
                                                                                                       wallX -= floor(wallX);
                                                                                                       double wallU = side == 0
                                                                                                       ? (rdx > 0 ? wallX : 1.0 - wallX)
                                                                                                       : (rdy > 0 ? 1.0 - wallX : wallX);

                                                                                                       /* wall shade by distance, darker on Y-facing sides */
                                                                                                       double shade = dist / 9.0 + (side ? 0.12 : 0.0);
                                                                                                       int wi = (int)(shade * wall_n);
                                                                                                       if (wi < 0) wi = 0;
                                                                                                       if (wi >= wall_n) wi = wall_n - 1;
                                                                                                       char wc = (dist > 14.0) ? ' ' : wall_ramp[wi];

                                                                                                       /* is this column hitting the cell with the color code? -> texture column */
                                                                                                       int texCol = -1;
                                                                                                       int panel = 0;
                                                                                                       if (hit && mapX == codeX && mapY == codeY) panel = 1;
                                                                                                       else if (hit && mapX == wX && mapY == wY) panel = 2;
                                                                                                       int isExit = (hit && solved && mapX == exitX && mapY == exitY);
                                                                                                       if (panel) {
                                                                                                           if (wallU >= PANEL_U0 && wallU < PANEL_U1)
                                                                                                               texCol = (int)((wallU - PANEL_U0) / (PANEL_U1 - PANEL_U0) * TW);
                                                                                                           if (texCol >= TW) texCol = TW - 1;
                                                                                                       }

                                                                                                       for (int y = 0; y < rows; y++) {
                                                                                                           Cell *cell = &screen[(size_t)y * W + x];
                                                                                                           char c;
                                                                                                           if (y < top) {
                                                                                                               /* Completely black night sky. */
                                                                                                               c = ' ';
                                                                                                               cell->fg = 0;
                                                                                                               cell->bg = 16;
                                                                                                           } else if (y > bot) {
                                                                                                               /* World-space floor: the pattern is anchored to maze
                                                                                                                *                                                                                       coordinates, so it visibly slides as the player moves. */
                                                                                                               double rowd = (rows / 2.0) / (y - rows / 2.0 + 0.5);
                                                                                                               int fi = (int)(rowd / 6.0 * floor_n);
                                                                                                               if (fi < 0) fi = 0;
                                                                                                               if (fi >= floor_n) fi = floor_n - 1;
                                                                                                               double floor_x = px + rowd * rdx;
                                                                                                               double floor_y = py + rowd * rdy;
                                                                                                               double tile_x = floor_x * 2.0;
                                                                                                               double tile_y = floor_y * 2.0;
                                                                                                               int tx = (int)floor(tile_x), ty = (int)floor(tile_y);
                                                                                                               double frac_x = tile_x - floor(tile_x);
                                                                                                               double frac_y = tile_y - floor(tile_y);
                                                                                                               unsigned grit = glitch_hash((unsigned)tx, (unsigned)ty, 0xf100u);
                                                                                                               int seam = frac_x < 0.035 || frac_y < 0.035;
                                                                                                               c = seam ? '.' : floor_ramp[fi];
                                                                                                               cell->fg = current_level >= 2 ? level_color(current_level) : (unsigned char)(fi < 2 ? 238 : (fi < 4 ? 240 : 244));
                                                                                                               if (!seam && grit % 13u == 0u && frac_x > 0.18 && frac_y > 0.18)
                                                                                                                   c = (grit & 1u) ? ':' : '`';
                                                                                                           } else {
                                                                                                               /* Procedural staggered stone blocks. Mortar and chips are
                                                                                                                *                                                                                       based on the hit position, not screen-space noise. */
                                                                                                               double v = (y - top + 0.5) / (double)(bot - top + 1);
                                                                                                               int brick_row = (int)(v * 8.0);
                                                                                                               double row_v = v * 8.0 - brick_row;
                                                                                                               double shifted_u = wallU * 4.0 + ((brick_row & 1) ? 0.5 : 0.0);
                                                                                                               double col_u = shifted_u - floor(shifted_u);
                                                                                                               unsigned stone = glitch_hash((unsigned)mapX, (unsigned)mapY, (unsigned)(side + 31));
                                                                                                               int mortar = row_v < 0.055 || col_u < 0.035;
                                                                                                               unsigned detail = glitch_hash((unsigned)(wallU * 1024.0), (unsigned)(v * 1024.0), stone);
                                                                                                               c = wc;
                                                                                                               if (mortar) {
                                                                                                                   c = (dist > 14.0) ? ' ' : ':';
                                                                                                                   cell->fg = current_level >= 2 ? level_color(current_level) : 238;
                                                                                                               } else {
                                                                                                                   int tone;
                                                                                                                   int fade = (int)(dist * 0.45);
                                                                                                                   if (current_level >= 2) {
                                                                                                                       /* Uniform level colour (no per-stone hue variation). */
                                                                                                                       tone = level_color(current_level);
                                                                                                                   } else {
                                                                                                                       tone = 241 + (int)((detail >> 8) % 8u) - fade - (side ? 2 : 0);
                                                                                                                       if (tone < 232) tone = 232;
                                                                                                                   }
                                                                                                                   cell->fg = (unsigned char)tone;
                                                                                                                   if (detail % 113u == 0u) c = '.';
                                                                                                                   else if (detail % 197u == 0u) c = ';';
                                                                                                                   else if (detail % 251u == 0u) c = '`';
                                                                                                               }
                                                                                                               if (texCol >= 0) {
                                                                                                                   double v = (y - top + 0.5) / (double)(bot - top + 1);
                                                                                                                   if (v >= PANEL_V0 && v < PANEL_V1) {
                                                                                                                       int ty = (int)((v - PANEL_V0) / (PANEL_V1 - PANEL_V0) * TH);
                                                                                                                       if (ty >= TH) ty = TH - 1;
                                                                                                                       const Cell *tc = (panel == 2) ? &texW[ty][texCol] : &tex[ty][texCol];
                                                                                                                       cell->c = tc->c;
                                                                                                                       cell->fg = tc->fg;
                                                                                                                       cell->bg = tc->bg;
                                                                                                                       cell->tag = tc->tag;
                                                                                                                       cell->slot = (panel == 2 && dist <= REACH_DIST) ? tc->slot : 0;
                                                                                                                       continue;
                                                                                                                   }
                                                                                                               }
                                                                                                           }
                                                                                                           cell->c = c;
                                                                                                           if (isExit && y >= top && y <= bot) {   /* open exit: green # */
                                                                                                               static const unsigned char egreen[9] = {46, 46, 40, 40, 34, 34, 28, 28, 22};
                                                                                                               cell->c = '#'; cell->fg = egreen[wi]; cell->bg = 0;
                                                                                                           }
                                                                                                       }
                                                                                                   }

                                                                                                   int aim_slot = screen[(size_t)(rows / 2) * W + W / 2].slot;   /* rectangle under the crosshair */
                                                                                                   /* 1-character white outline around the Bl letters (drawn just outside them, on the panel) */
                                                                                                   {
                                                                                                       memset(edge, 0, pixels);
                                                                                                       {
                                                                                                           for (int y = 0; y < rows; y++)
                                                                                                               for (int x = 0; x < W; x++) {
                                                                                                                   if (screen[(size_t)y * W + x].tag != 2) continue;
                                                                                                                   int near = 0;
                                                                                                                   for (int dy = -1; dy <= 1 && !near; dy++)
                                                                                                                       for (int dx = -1; dx <= 1; dx++) {
                                                                                                                           int nx = x + dx, ny = y + dy;
                                                                                                                           if (nx < 0 || ny < 0 || nx >= W || ny >= rows) continue;
                                                                                                                           if (screen[(size_t)ny * W + nx].tag == 1) { near = 1; break; }
                                                                                                                       }
                                                                                                                       if (near) edge[(size_t)y * W + x] = 1;
                                                                                                               }
                                                                                                               for (size_t i = 0; i < (size_t)W * rows; i++)
                                                                                                                   if (edge[i]) { screen[i].c = ' '; screen[i].fg = 255; screen[i].bg = 255; }
                                                                                                       }
                                                                                                   }

                                                                                                   /* glitchy entity sprite: depth-tested against the walls, 3D view only (never on the minimap) */
                                                                                                   if (!noent) {
                                                                                                       double rx = ent.x - px, ry = ent.y - py;
                                                                                                       double invDet = 1.0 / (plx * diry - dirx * ply);
                                                                                                       double tX = invDet * (diry * rx - dirx * ry);
                                                                                                       double tY = invDet * (-ply * rx + plx * ry);   /* depth */
                                                                                                       if (tY > 0.15 && tY < 40.0) {
                                                                                                           static const unsigned char GP[6] = {201, 51, 46, 255, 196, 226};
                                                                                                           static const char GC[] = "01#@%&$!?/\\|<>=+*";
                                                                                                           double scrX = (W / 2.0) * (1.0 + tX / tY);
                                                                                                           int sh = (int)(rows / tY * 0.95), sw = (int)(W / (2.0 * planeLen) * 0.7 / tY);
                                                                                                           if (sh < 2) sh = 2;
                                                                                                           if (sw < 1) sw = 1;
                                                                                                           int sy0 = rows / 2 - sh / 2, sx0 = (int)scrX - sw / 2;
                                                                                                           unsigned gt = (unsigned)(t * 12.0);
                                                                                                           for (int yy = 0; yy < sh; yy++) {
                                                                                                               int sy = sy0 + yy;
                                                                                                               if (sy < 0 || sy >= rows) continue;
                                                                                                               double v = (yy + 0.5) / sh;
                                                                                                               unsigned hr = glitch_hash(gt, (unsigned)yy * 7u + 3u, 1u);
                                                                                                               int shift = (hr % 100 < 28) ? (int)((hr >> 8) % (unsigned)(sw / 2 + 2)) - (sw / 4 + 1) : 0;   /* scanline tearing */
                                                                                                               for (int xx = 0; xx < sw; xx++) {
                                                                                                                   int sx = sx0 + xx + shift;
                                                                                                                   if (sx < 0 || sx >= W || zbuf[sx] <= tY) continue;
                                                                                                                   double u = ((xx + 0.5) / sw) * 2.0 - 1.0, au = fabs(u);
                                                                                                                   int in = (v < 0.28 && au < 0.45) ||                 /* head  */
                                                                                                                   (v >= 0.28 && v < 0.68 && au < 0.9) ||     /* torso */
                                                                                                                   (v >= 0.68 && au > 0.1 && au < 0.7);       /* legs  */
                                                                                                                   if (!in) continue;
                                                                                                                   unsigned h = glitch_hash(gt, (unsigned)(sx * 131 + sy * 17), 2u);
                                                                                                                   if (h % 100 < 12) continue;                          /* dropped pixels */
                                                                                                                       Cell *c = &screen[(size_t)sy * W + sx];
                                                                                                                   c->c = GC[(h >> 4) % (sizeof GC - 1)];
                                                                                                                   c->fg = GP[(h >> 9) % 6];
                                                                                                                   c->bg = ((h >> 16) % 6 == 0) ? GP[(h >> 20) % 6] : 16;
                                                                                                                   if (c->bg != 16) c->fg = 16;
                                                                                                                   c->tag = 0;
                                                                                                                   c->slot = 0;
                                                                                                               }
                                                                                                           }
                                                                                                       }
                                                                                                       aim_slot = screen[(size_t)(rows / 2) * W + W / 2].slot;   /* the entity can block the panel */
                                                                                                   }

                                                                                                   if (lost || won) {
                                                                                                       if (won) {
                                                                                                           char hb[64];
                                                                                                           snprintf(hb, sizeof hb, "time left %d:%02d - press X to quit", (int)time_left / 60, (int)time_left % 60);
                                                                                                           draw_end(screen, W, rows, "YOU WIN", 46, hb);
                                                                                                       } else draw_end(screen, W, rows, "YOU LOSE", 196, "press X to quit");
                                                                                                   } else {
                                                                                                       draw_crosshair(screen, W, rows);
                                                                                                       draw_timer(screen, W, rows, show_map ? 33 : 0, (int)ceil(time_left));
                                                                                                       draw_stamina(screen, W, rows, stamina, sprint_locked || stamina < 25.0);
                                                                                                   }
                                                                                                   draw_depth(screen, W, rows, current_level);

                                                                                                   /* minimap overlay (digits already stored as '#') */
                                                                                                   if (show_map && !lost && !won) {
                                                                                                       int mr = 7, mc = 15; /* radius in cells (rows / cols) */
                                                                                                       int cx = (int)floor(px), cy = (int)floor(py);
                                                                                                       for (int dy = -mr; dy <= mr; dy++) {
                                                                                                           for (int dx = -mc; dx <= mc; dx++) {
                                                                                                               int sy = 1 + dy + mr, sx = 1 + dx + mc;
                                                                                                               if (sy >= rows || sx >= W) continue;
                                                                                                               char c = is_wall(cx + dx, cy + dy) ? '#' : '.';
                                                                                                               if (dx == 0 && dy == 0) {
                                                                                                                   /* arrow showing facing direction */
                                                                                                                   double a = fmod(angle + 2 * M_PI * 4, 2 * M_PI);
                                                                                                                   int oct = (int)floor((a + M_PI / 4) / (M_PI / 2)) % 4;
                                                                                                                   c = ">v<^"[oct];
                                                                                                               }
                                                                                                               Cell *m = &screen[(size_t)sy * W + sx];
                                                                                                               m->c = c;
                                                                                                               m->fg = 0;
                                                                                                               m->bg = 0;
                                                                                                               m->slot = 0;
                                                                                                           }
                                                                                                       }
                                                                                                   }

                                                                                                   /* ----- press a rectangle (mouse click or crosshair + E/Space) ----- */
                                                                                                   {
                                                                                                       int target = 0;
                                                                                                       if (click_pending && click_x >= 0 && click_x < W && click_y >= 0 && click_y < rows)
                                                                                                           target = screen[(size_t)click_y * W + click_x].slot;
                                                                                                       if (!target && act_pending) target = aim_slot;
                                                                                                       if (target && !solved && !lost && !won) {
                                                                                                           int s = target - 1;
                                                                                                           guess[s] = guess[s] < 0 ? 0 : (guess[s] + 1) % 8;
                                                                                                           if (guess[0] == code[0] && guess[1] == code[1] && guess[2] == code[2] && guess[3] == code[3]) {
                                                                                                               solved = 1;
                                                                                                               if (fx_ok) fx_play(&fx_open);
                                                                                                           }
                                                                                                       }
                                                                                                       click_pending = 0;
                                                                                                       act_pending = 0;
                                                                                                   }

                                                                                                   /* ----- output: only the cells that changed since the last frame, in a single write ----- */
                                                                                                   fps_frames++;
                                                                                                   double fps_now = now_sec();
                                                                                                   if (fps_now - fps_window_start >= 0.5) {
                                                                                                       fps_display = (int)(fps_frames / (fps_now - fps_window_start) + 0.5);
                                                                                                       fps_frames = 0;
                                                                                                       fps_window_start = fps_now;
                                                                                                   }
                                                                                                   char status[256];
                                                                                                   snprintf(status, sizeof status,
                                                                                                            " ZQSD move | Shift sprint | K/L turn | M map | E/click panel | X quit | FPS %d | pos %.1f,%.1f ",
                                                                                                            fps_display, px, py);
                                                                                                   int sl = (int)strlen(status);
                                                                                                   if (sl > W) sl = W;

                                                                                                   /* pack the frame: glyph | fg << 8 | bg << 16.  A space has no visible foreground, so it is dropped. */
                                                                                                   for (int y = 0; y < rows; y++) {
                                                                                                       const Cell *src = &screen[(size_t)y * W];
                                                                                                       uint32_t *dst = &kcur[(size_t)y * W];
                                                                                                       for (int x = 0; x < W; x++) {
                                                                                                           unsigned ch = src[x].c ? (unsigned char)src[x].c : ' ';
                                                                                                           dst[x] = ch | (ch == ' ' ? 0u : (unsigned)src[x].fg << 8) | (unsigned)src[x].bg << 16;
                                                                                                       }
                                                                                                   }
                                                                                                   for (int i = 0; i < W; i++) kcur[(size_t)rows * W + i] = i < sl ? (unsigned char)status[i] : ' ';

                                                                                                   size_t o = 8;                                   /* bytes 0..7 are reserved for the "begin synchronized update" marker */
                                                                                                   if (need_clear) { memcpy(out + o, "\x1b[0m\x1b[2J", 8); o += 8; need_clear = 0; tfg = tbg = 0; }
                                                                                                   o += encode_frame(out + o, kcur, kprev, W, H, !prev_valid, (int)(frame_no % (unsigned long)H), &tfg, &tbg);
                                                                                                   /* Synchronized output (DEC mode 2026): the terminal shows the whole frame at once instead of half-drawn frames.
                                                                                                    * Terminals that do not know it ignore it. Nothing is sent for a frame without any change. */
                                                                                                   size_t off = 8;                                   /* first byte to send; o == 8 means nothing changed, nothing is sent */
                                                                                                   if (o > 8 && use_sync) { memcpy(out, "\x1b[?2026h", 8); memcpy(out + o, "\x1b[?2026l", 8); o += 8; off = 0; }
                                                                                                   while (off < o) {
                                                                                                       ssize_t wr = write(STDOUT_FILENO, out + off, o - off);
                                                                                                       if (wr < 0) {
                                                                                                           if (errno == EINTR) continue;
                                                                                                           if (errno == EAGAIN) { usleep(500); continue; }
                                                                                                           break;
                                                                                                       }
                                                                                                       off += (size_t)wr;
                                                                                                   }
                                                                                                   { uint32_t *tmp = kprev; kprev = kcur; kcur = tmp; }
                                                                                                   prev_valid = 1;
                                                                                                   frame_no++;
                                                                                                   if (!interactive) break; /* non-tty: render one frame and exit (for testing) */

                                                                                                       /* frame pacing against absolute deadlines, so sleep overshoot never piles up */
                                                                                                       next_frame += FRAME_TIME;
                                                                                                   double now_t = now_sec();
                                                                                                   if (next_frame > now_t) {
                                                                                                       double w = next_frame - now_t;
                                                                                                       struct timespec ts;
                                                                                                       ts.tv_sec = (time_t)w;
                                                                                                       ts.tv_nsec = (long)((w - (double)ts.tv_sec) * 1e9);
                                                                                                       nanosleep(&ts, NULL);
                                                                                                   } else next_frame = now_t;   /* running behind: do not try to catch up */
                                                                                               }

                                                                                               free(screen);
                                                                                               free(zbuf);
                                                                                               free(edge);
                                                                                               free(out);
                                                                                               free(kcur);
                                                                                               free(kprev);
                                                                                               if (!interactive) printf("\n");
                                                                                               return 0;
                                                                                           }
