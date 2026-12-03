# Quick resume

**Decision (2026-12-03): when the game stops running (the lid closed, the HOME Menu, or
the end of the program) it is saved to a file of its own, `SAVEGAME/RESUME`, and the
next start loads it straight away, without the movies and the menus.** The top screen
says `RESUMED` for two seconds. The file is removed as soon as it is loaded, and as soon
as the game runs again after the lid or the HOME Menu, so it only ever holds the moment
the game stopped.

## What is saved

**A resume is an ordinary saved game** (`Game::resume_state`): the same Flex archive the
save screen writes, under the name `QUICK RESUME`. Nothing more is needed, because a
load in this port does not resume running scripts anyway: the kernel's processes are not
saved (entries 100 and up), and `load_save_file` rebuilds the fast area as on arrival,
with its many fixes for items whose process was lost (keypads, timers, platforms,
lasers, guns, steam, spider bombs, dying NPCs). A resume taken in play therefore holds
what an F4 quick save taken at that moment would, and loads back the same way.

Saved at a moment where that is not enough, the resume falls back to **the last saved
game this session wrote or loaded** (an autosave, a slot, a quick save, or the resume it
started from), kept in memory (about 260 KB). The top screen then says
`RESUMED FROM THE LAST SAVE`.

| Moment | What the resume holds | Loaded back |
| ------ | --------------------- | ----------- |
| In play, in a fight, in a jump | this moment | the same place, the fight goes on |
| In-game menu, options, load or save screen, a question (F4, F5) | this moment | in play at the same place, the menu closed |
| A keypad's screen | this moment | in front of the keypad, closed; its KEYPAD script is dropped and the keypad freed (`load_save_file`), so the code is entered again |
| A computer's screen, Weasel's shop | this moment | in front of it, closed; the script that opened it is dropped, used again it opens again |
| A movie (cutscene, conversation, briefing) | the last save | where that save was |
| A robot taken over from a camera monitor | the last save | the load would give the control back to the player |
| The player dead | the last save | as the player would load it |
| No game (start-up movies and menu, the end credits) or a new game not yet saved | nothing: an older resume file is removed | the normal start-up |
| A load or a new game chosen, not yet started (between two frames) | that save (or nothing for a new game) | that save |

The movie is the case that matters: the script that played it is what continues the
story after it (another movie, a teleport to the next map, the end of a mission), and a
load drops it, so a save taken during the movie could lose that part for good. The last
save is safe there: the autosave already waits for the end of the movie's script before
saving (issue #47).

What a resume does not keep, as no save does: the scripts running at that moment (an
elevator mid-ride, a door mid-slide: they are rebuilt as on arrival), the music's
position (it restarts at the start of its track), and the camera, which is put on the
player.

`e2e/resume_tests.cpp` checks each case on PC (it needs `data/`, not the private saves):
in play, under the in-game menu, on a keypad's screen (loaded, the keypad is free and
opens its screen again), on a computer's screen, during a movie (the last save), with a
robot taken over, with no game, and a damaged resume file.

## When it is written

**In the APT hooks, synchronously, on the game's own thread** (`QuickResume` in
`platform/3ds/game/main.cpp`). libctru calls every hook from inside `aptMainLoop`, which
the main loop calls between two frames, so the game is never caught halfway through an
update:

| Hook | When | Then |
| ---- | ---- | ---- |
| `APTHOOK_ONSLEEP` | the lid closed | the resume is written |
| `APTHOOK_ONSUSPEND` | the HOME button, or POWER (which opens the HOME Menu's power menu) | the resume is written |
| `APTHOOK_ONWAKEUP`, `APTHOOK_ONRESTORE` | the lid opened, back from the HOME Menu | the file is removed: the game is played past it |
| end of the main loop | closed from the HOME Menu, or the power off | written again only if not already there |

The system waits for these hooks. In `aptHandleSleep` the hook runs before
`APT_ReplySleepNotificationComplete`, and the console only sleeps after that reply; in
`aptJumpToHomeMenu` it runs before the screens are handed to the HOME Menu. Closing the
game from the HOME Menu wakes it with a cancel, for which libctru calls no `ONRESTORE`,
so the file written at `ONSUSPEND` is still there and the end of the loop does not write
it again (were it removed, the end of the loop would write it again).
`APTHOOK_ONEXIT` is not used: it comes from `aptExit`, after `main` returned and the game
was destroyed.

The write is `write_file_replacing`: to `RESUME.tmp` first, then renamed over `RESUME`.
The SD card refuses a rename onto an existing file, so there the old one is removed
first; cut short in the write, the old resume is whole; cut short between the remove and
the rename (a few microseconds), there is no resume and the next start is the normal one,
with every slot and the autosave untouched. The background writer's queue (the autosave)
is waited for first (`finish_saves`).

Each write leaves one line in `sdmc:/3ds/crusader/resume.txt`: why (`lid`, `HOME`,
`exit`), what (`this moment`, `the last save`, `nothing`) and how long it took. After a
resume the bottom screen's stats line shows it for ten seconds.

## When it is used

**At start-up, straight away, no question.** Quick resume should feel like the console's
own suspend: open the lid or start the game, and it is where it was. If `RESUME` is
there, `Game::load_resume` reads it, removes it, then loads it; the start-up movies and
menu are skipped. Removing it before the load means that a resume that crashes the game
is not tried again: the next start is the normal one. A file that cannot be read or is
not a saved game is removed too, and the game starts normally.

No date comparison with the regular saves is needed: the file is removed whenever the
game runs again, and the regular saves are only written while it runs, so a resume file
that exists is always newer than every save.

## Checked on the console

On a classic 3DS (2026-12-03), each resumed as described: the lid closed in a fight,
then the game played on and closed from the HOME Menu (resumed where HOME was pressed,
not where the lid closed); the HOME Menu in play; the HOME Menu on a keypad's screen
(back in front of the keypad, usable); the HOME Menu during a cutscene (`RESUMED FROM
THE LAST SAVE`); and the HOME Menu at the start-up menu (the normal start-up). A
write took 148 ms (the stats line after a resume, read from `resume.txt`), the time an
autosave takes on the SD card: well within what the lid and the HOME Menu wait for.

## Consequences

- **A crash or a flat battery in play leaves no resume**: the next start is the normal
  one, with the autosave. A flat battery during sleep does: it was written when the lid
  closed.
- **The six slots, the quick save and the autosave are never touched** by a resume;
  `RESUME` is not a `SAVEGAME.<n>` file and the load screen does not list it.
- **PC**: the engine part (`resume_state`, `write_resume`, `load_resume`) is
  platform-free; a PC front end could save on closing the window the same way.
