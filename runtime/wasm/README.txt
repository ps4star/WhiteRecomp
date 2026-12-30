WhiteRecomp in a web browser (experimental)

1. Double-click Start.bat (or run: webserve.exe -open). It finds FINAL FANTASY XIII in your Steam
   libraries (or pass -game "D:\path\to\FINAL FANTASY XIII") and opens http://localhost:8080/ in your
   default browser. Keep its window open while you play; close it to stop.
2. Use a current Chrome, Edge, Brave or Firefox (it needs 64-bit WebAssembly with threads).

- The game is drawn on your GPU with WebGPU (Chrome, Edge and Brave have it; Firefox only in recent
  versions). A browser without WebGPU gets the old CPU renderer, which is very slow in 3D scenes (about
  1 fps); ?XRC_GPU=sw in the address bar forces that one. The size is 1280x720 by default (960x540 on the CPU
  renderer); change it in the address bar: http://localhost:8080/?XRC_GAME_ARGS=-Width=1920%20-Height=1080
  (any other .cfg setting works the same way, e.g. &XRC_LANGUAGE=japanese).
- Sound starts with your first click or key press on the page (the browser's rule). No movies yet
  (they are skipped).
- F1 opens the game's options menu: arrow keys, Enter and Esc, or the mouse. The options are kept in the
  browser's storage for this site.
- Keyboard: the game's own keys. A gamepad works too (press a button once so the browser shows it).
- Saves stay in the browser's storage for this site. "Saves" (top right) imports your ff13-NN.dat files
  or exports the browser's ones.
- The server only listens on this computer (127.0.0.1): nothing is shared on your network.
