# ddfix – DirectDraw/Win32 shim injected into game.dll (a Win32 EXE)

`ddfix.c` is compiled freestanding for i386, linked at 0x87c000 and appended to `game.dll` as a new
RWX section (`.ddfix`) by `patch_pe.py`. The EXE entry point is redirected to `ddfix_entry`, which
patches the IAT (DirectDrawCreate, CreateWindowExA, RegisterClassA, Get/SetCursorPos, ClipCursor,
ClientTo/ScreenToClient) and, via DirectDrawCreate, the ddraw COM vtables (IDirectDraw/2/4 and
IDirectDrawSurface4). `.rdata` is made writable so the IAT can be patched without VirtualProtect.

Rebuild: `./build.sh` (uses ../game.dll.orig, writes game_patched.dll), then copy over game.dll.
Settings: `ddfix.ini` next to game.dll (see comments in it).

What it does
* exclusive fullscreen + SetDisplayMode(800x600x16) + flip chain  ->  normal cooperative level, plain primary,
  private 800x600 RGB565 3D back buffer; Flip() = stretched present into a borderless window on the chosen monitor
* GetSurfaceDesc of the primary reports 800x600x16, surfaces created without pixel format get RGB565
  (they used to inherit the 16 bpp display mode)
* mouse is translated between the real window and the game's 800x600 "screen at 0,0"
* Z-order bug: Wine made the flip-chain back buffer desktop-sized (1920x1080) while the game's Z buffer is
  800x600, so wined3d disabled depth ("Depth stencil is smaller than the color buffer"); the private
  800x600 back buffer fixes this.
