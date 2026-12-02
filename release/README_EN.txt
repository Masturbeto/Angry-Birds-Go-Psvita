ANGRY BIRDS GO! FOR PS VITA (port of the Android game)
=====================================================

This VPK does NOT contain the game: you need your own Angry Birds Go! APK,
version 2.9.1 (armeabi-v7a). The game installs itself from your APK.

REQUIREMENTS
------------
- PS Vita with HENkaku / Enso.
- kubridge.skprx plugin in ur0:tai/ (under *KERNEL in config.txt).
- libshacccg.suprx extracted (for example with ShaRKBR33D).
- About 800 MB free on ux0: (the game data is unpacked there).

INSTALLATION
------------
1. Install the VPK with VitaShell.
2. Copy your Angry Birds Go! 2.9.1 APK to this folder:
       ux0:data/abgo/
   (create the folder if it does not exist; the .apk file name does not matter).
3. Start the game. The first time you will see "Instalando el juego..."
   (installing) with a progress bar while it unpacks and prepares the
   files. This takes a few minutes.
4. When it finishes, the game starts. The first races load slower because
   textures and shaders are being prepared; after that it is fast.
5. You can delete the APK from ux0:data/abgo/ afterwards to free space.

If the APK is not version 2.9.1, the game tells you on screen.

CONTROLS
--------
Touch screen: always works, just like on Android.

In menus (on-screen cursor):
  D-pad / left stick / right stick : move the cursor
  Cross  : tap where the cursor is
  Circle : back
  L / R  : previous / next page

In races:
  D-pad / left stick / L / R : steer
  Cross or Square            : bird ability
  Circle (hold) + D-pad      : aim and launch with the slingshot
  START                      : pause / resume

SELECT : switch between menu and race controls by hand
         (in case the game is not detected correctly).

DATA
----
Save game and game data: ux0:data/abgo/
Log file (for bug reports): ux0:data/abgo/loader.log

Non-profit fan project. Angry Birds Go! belongs to Rovio Entertainment.
Not affiliated with Rovio, Exient or Sony.
