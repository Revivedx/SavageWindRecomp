# Tilink Beats (experimental)

<img src="media/tilink-beats.svg" alt="Tilink Beats" width="140" align="right">

Tilink Beats is a radio for the Master Cycle Zero: ride, hold R, pick a station. It is **experimental**: it works on
our machines, it may not on yours, and it can change or go away in a later version. Every station is **off** until you
turn it on, and with all of them off the game plays exactly as before.

| Station | What it plays | Needs |
|---|---|---|
| **Hyrule FM** | The game's own music in random order, from your game files | Nothing |
| **My Music** | Your own music files, in random order | Files in the `music` folder |
| **YouTube Music** | Your own YouTube Music (your liked songs) | Windows, Google Chrome or Microsoft Edge signed in to music.youtube.com |
| **SheikaTunes** | A YouTube Music playlist of your choice | The same, and the YouTube Music station on |

## Turn it on

Open the Savage Wind menu (F1) > **Audio** > **Tilink Beats (experimental)**.

| Option | What it does |
|---|---|
| Hyrule FM | Turns the station of the game's music on. |
| Radio volume | How loud the stations are, 0 to 100% (40% to begin with). |
| My Music | Turns the station of your own files on. |
| YouTube Music | Turns the station of your own YouTube Music on. |
| SheikaTunes | Turns the playlist station on. |
| SheikaTunes playlist | The playlist's link: `https://music.youtube.com/playlist?list=...`. |
| Keep playing on foot | The radio goes on when you get off the cycle, wherever you go. |

## Use it

You need the Master Cycle Zero (The Champions' Ballad). While riding:

| Do this | To |
|---|---|
| Hold **R** | Open the station selector |
| Right stick, d-pad left / right or the mouse wheel, with R held | Move through the stations |
| Let go of **R** | Tune the station under the cursor (**Off** turns the radio off) |
| Press **R** shortly | Next track |
| Numpad **+** / **-** | Radio volume up / down |
| **5** / **6** | Previous / next track |

While a station plays, the game's own music is silent; its other sounds stay. The radio stops during cutscenes and
conversations and comes back after them.

The radio is the cycle's:

- Get off and it keeps playing from where you left the cycle: loud beside it, fainter as you walk away, silent past
  about 45 m. With **Keep playing on foot** it follows you instead.
- When the cycle vanishes (put away with the rune, wrecked, sunk) the radio stops at once.
- When the cycle runs out of energy the radio goes off, and comes back when you feed it.

## My Music

Put your files in the `music` folder next to `savagewind.ini` (the option shows where it is and how many files it
found), or in folders inside it, up to four deep. mp3, ogg, opus, flac, wav, m4a and aac files play. The folder is read
again every few seconds while you ride, so you can add files with the game open. The name and artist shown are the ones
written in the file, or else the file's name.

Nothing comes with Savage Wind, and your files are only read: they aren't copied, changed or sent anywhere.

## The YouTube Music stations

Savage Wind doesn't play, download or keep any of this music. It opens music.youtube.com in a small window of your
own browser, with your own account, and sends it the same play, pause, next and previous your keyboard's media keys
send. The music is played by your browser. What that means:

- **Sign in first.** Open music.youtube.com in Chrome or Edge once and sign in. Without a session the station stays on
  "Waiting for YouTube Music".
- **It takes about ten seconds to start** the first time: the browser has to open the page.
- **A sliver of a window shows in a corner of the screen** while the page starts (the page won't start its player in a
  window that was never on screen). It is minimized as soon as the music plays.
- **The radio volume moves your browser's volume** in Windows' mixer, for everything that browser plays, and puts it
  back when the radio stops.
- **Adverts and what plays next are YouTube Music's**, as they would be in your browser.
- **The window closes** when you turn the radio off, when the cycle is gone, and when you close the game.

## Known limits

- The YouTube Music stations are Windows only for now. On Linux, the Steam Deck and macOS only Hyrule FM is there.
- Spotify and other services aren't supported.
- The parked cycle's radio plays from the spot where you got off: if the cycle rolls away on its own, the sound stays
  at that spot.
- R is also Throw: on the cycle, R belongs to the radio while a station is turned on.

## Something wrong?

Turn the stations off and the game is as it was. To report a problem, open an issue with your `savagewind.log`: the
radio writes what it does on lines that start with `[tilinkbeats]`.
