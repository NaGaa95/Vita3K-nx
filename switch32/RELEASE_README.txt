Vista @VERSION@

Vista runs PlayStation Vita games and homebrew on the original Nintendo
Switch, natively.

What you need
- A Switch 1 on Atmosphère 1.9.1 to 1.12.2
- Xenosphere for your Atmosphère version: https://aks796.github.io/xenosphere/
- A game on your Switch to start Vista over (hold R while starting it)
- Your own games: Vita games you dumped (.pkg with work.bin, or a NoNpDrm or
  FAGDec dump) and homebrew (.vpk)
- Signature patches, only for HOME menu icons and shortcuts

Installing
1. Copy the switch folder from this zip to the root of your SD card. Use a
   card reader or Hekate's USB mode, not DBI.
2. Install the Xenosphere for your Atmosphère version and restart. Copy what's
   in its atmosphere folder into the SD card's atmosphere folder: never
   replace or delete that folder itself.
3. Hold R while starting any game, then open Vista in the Homebrew Menu.
   Setup does the rest.

Updating: Settings > Software Update installs it, or replace
switch/vista/vista.nro by hand. From RC1, replace switch/vista/vista.nro by
hand this once; after that, Vista updates itself.

Games go in switch/vista/install. Your own music can go in
switch/vista/music/home and switch/vista/music/store (mp3, m4a or ogg).
WHERE THINGS GO.txt has the rest.

Problems: post in the Discord (discord.gg/aZfS5TEeTh) with vista.log and
boot.log from switch/vista, the game and its title ID.

Source: https://github.com/aks796/Vista (GPL v2 or later)
