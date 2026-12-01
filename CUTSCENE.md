# Menu-to-Depth-1 cutscene test build

The cutscene is integrated directly in `game.c`; no wrapper or macro interception is needed.

## Pull

```bash
git fetch origin
git switch copilot/menu-to-depth1-cutscene
```

## Build and run

Use the normal build command:

```bash
gcc -O3 -march=native -flto -o game game.c -lm -lpthread -ldl
./game
```

After selecting a difficulty and confirming it, the short menu transition plays before Depth 1 starts.
