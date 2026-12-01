# Menu-to-Depth-1 cutscene test build

This branch adds `game_transition.c` without modifying the existing `game.c` intro script.

## Pull

```bash
git fetch origin
git switch copilot/menu-to-depth1-cutscene
```

## Build

Run this instead of the normal `gcc ... -o game game.c ...` command:

```bash
gcc -O3 -march=native -flto -o game game_transition.c -lm -lpthread -ldl
```

`game_transition.c` includes `game.c`, so `miniaudio.h` and the assets remain beside the source files as before.

## Behavior

After a difficulty is selected, the terminal freezes briefly and shows a yellow-speaker struggle against the script while the system rejects `exit`, Ctrl+C, and `kill`. It then announces **DEPTH 1**, runs a brief glitch, and hands control to the existing game loop.
