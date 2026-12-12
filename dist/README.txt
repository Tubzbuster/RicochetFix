================================================================================
  RicochetFix - borderless, scaled Ricochet for modern PCs
================================================================================
  Works with: Ricochet Infinity
              Ricochet Lost Worlds
              Ricochet Lost Worlds: Recharged
  Project:    https://github.com/Tubzbuster/RicochetFix
================================================================================

INSTALL
-------
  1. Copy winmm.dll and RicochetFix.ini into the game folder:

       Ricochet Infinity ........ next to RicochetInfinity.exe
       Ricochet Lost Worlds ..... next to Ricochet.exe
       Lost Worlds: Recharged ... next to RicochetRecharged.exe

  2. Start the game the way you normally do. That's it.

  To uninstall, delete winmm.dll and RicochetFix.ini.

WHAT IT DOES
------------
  * Runs the game in a borderless window covering your whole screen instead
    of switching your monitor to 800x600.
  * Upscales the picture on your GPU with AMD FSR 1.0 (or bicubic / sharp
    pixels), keeping the 4:3 shape. The bars at the sides of a widescreen
    monitor show a soft blur of the picture's edges.
  * Resolution= in RicochetFix.ini renders the game at exactly the size you
    choose (e.g. 2560x1440); bigger than your screen = supersampling.
  * Alt+Enter switches between borderless and a normal resizable window.
  * Alt-tab is instant and never minimises the game.
  * Mouse clicks line up with the scaled picture.

Settings are in RicochetFix.ini (open it with Notepad).

TROUBLESHOOTING
---------------
  * Nothing changed? Check that RicochetFix.log appears in the game folder
    after starting the game. If it doesn't, the DLL isn't being loaded.
    Rename winmm.dll to ddraw.dll and try again (both names work).
  * If you use DDrawCompat or dgVoodoo2 (they install as ddraw.dll), keep
    RicochetFix as winmm.dll. Try with and without them.
  * Linux / Steam Deck (Wine or Proton): set the launch option
      WINEDLLOVERRIDES="winmm=n,b" %command%
  * Picture looks soft, or the log says "Renderer: GDI": your PC couldn't
    start the GPU renderer (Direct3D 11 and Windows 10/11 needed for FSR).
    Updating your graphics driver usually helps.
  * Anything else: open an issue on GitHub and attach RicochetFix.log.

RicochetFix is unofficial and not affiliated with Reflexive Entertainment.
It contains no game code or data. You need your own copy of the game.
Released under the MIT License, provided as is, without warranty.
