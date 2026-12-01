/*
 * Build wrapper for the menu-to-Depth-1 transition.
 *
 * Build normally from the repository root:
 *   gcc -O3 -march=native -flto -o game game_transition.c -lm -lpthread -ldl
 *
 * The wrapper includes the existing game.c unchanged and intercepts the one
 * free(mscreen) call immediately after the difficulty menu closes.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void menu_transition_free(void *screen);

#define main game_original_main
#define free(mscreen) menu_transition_free(mscreen)
#include "game.c"
#undef free
#undef main

static void transition_push(char log[][160], int *nlog, const char *line)
{
    if (!line) return;
    if (*nlog >= 32) {
        memmove(log, log + 1, 31 * sizeof log[0]);
        *nlog = 31;
    }
    snprintf(log[*nlog], sizeof log[*nlog], "%s", line);
    (*nlog)++;
}

static void menu_transition_free(void *screen)
{
    /* Keep normal and non-interactive/test builds clean. */
    if (!isatty(STDIN_FILENO)) {
        free(screen);
        return;
    }

    if (music_playing)
        music_stop();

    char log[32][160] = {{0}};
    int nlog = 0;

    intro_push(log, &nlog, "SCENE 04: DIFFICULTY SELECTED");
    intro_render((const char (*)[160])log, nlog, 1,
                 "No. Wait—don't start it.", 0);
    intro_wait(1.7);

    intro_type_log(log, &nlog, "$ exit", 1,
                   "I can stop this before it loads.");
    intro_wait(0.6);

    intro_push(log, &nlog, "exit: command ignored");
    intro_push(log, &nlog, "script execution is already protected");
    intro_render((const char (*)[160])log, nlog, 1,
                 "Why is it ignoring me?", 0);
    intro_wait(1.8);

    intro_type_log(log, &nlog, "^C", 1,
                   "Stop. Stop—");
    intro_wait(0.45);

    intro_push(log, &nlog, "interrupt received");
    intro_push(log, &nlog, "interrupt ignored: protected scene");
    intro_render((const char (*)[160])log, nlog, 1,
                 "It isn't supposed to work like this.", 0);
    intro_wait(1.8);

    intro_type_log(log, &nlog, "$ kill -9 $$", 1,
                   "I am not letting it open that world.");
    intro_wait(0.55);

    intro_push(log, &nlog, "permission denied");
    intro_push(log, &nlog, "target: process-bound narrative");
    intro_render((const char (*)[160])log, nlog, 1,
                 "You can see me trying, can't you?", 0);
    intro_wait(1.8);

    intro_push(log, &nlog, "");
    intro_push(log, &nlog, "SCENE 04: DIFFICULTY SELECTED");
    intro_push(log, &nlog, "NEXT: LOAD DEPTH 1");
    intro_render((const char (*)[160])log, nlog, 1,
                 "No—don't load it. Don't—", 0);
    intro_wait(1.2);

    intro_push(log, &nlog, "resolving world...");
    intro_render((const char (*)[160])log, nlog, 0, NULL, 0);
    intro_wait(0.7);

    intro_push(log, &nlog, "restoring player state...");
    intro_render((const char (*)[160])log, nlog, 0, NULL, 0);
    intro_wait(0.7);

    intro_push(log, &nlog, "loading DEPTH 1");
    intro_render((const char (*)[160])log, nlog, 1,
                 "It's not listening.", 0);
    intro_wait(1.4);

    /* A short signal of the script handing control to the first maze. */
    intro_glitch((const char (*)[160])log, nlog);

    tcflush(STDIN_FILENO, TCIFLUSH);
    printf("\x1b[2J\x1b[H\x1b[?25l");
    fflush(stdout);

    free(screen);
}

int main(int argc, char **argv)
{
    return game_original_main(argc, argv);
}
