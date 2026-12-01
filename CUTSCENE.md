# Menu-to-Depth-1 cutscene test build

Pull the `copilot/menu-to-depth1-cutscene` branch and build with:

```bash
gcc -O3 -march=native -flto -o game game_transition.c -lm -lpthread -ldl
```

This wrapper includes the existing `game.c` and adds the transition after the difficulty menu closes. It does not modify the existing opening script.
