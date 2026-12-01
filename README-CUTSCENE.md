# Menu-to-Depth-1 cutscene test build

The cutscene is implemented directly in `game.c`, after the existing difficulty menu.

## Pull

```bash
git fetch origin
git switch copilot/menu-to-depth1-cutscene
```

## Build

```bash
gcc -O3 -march=native -flto -o game game.c -lm -lpthread -ldl
```

## Behavior

After a difficulty is selected, yellow-speaker lines and instant terminal responses show him trying to stop the game with `exit`, Ctrl+C, and `kill`. The script rejects each attempt, announces the selected difficulty and next Depth, then passes control to the existing game loop.
