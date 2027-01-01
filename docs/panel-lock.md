# The panel in step with the camera, and pictures in strips: first run

Two settings for less delay, both off until somebody has seen them work:

- **Panel follows the camera** (`panel_lock`, default `off`). The panel refreshes at the camera's rate instead of its own
  100 Hz, just after each picture is ready. Pictures are then shown once each and equally late. The refresh is placed so that
  98 in 100 are ready for it. One that is not gives way to the next: the picture before stays for a refresh more.
- **Pictures in strips** (`strip_form`, default `joined`), only for an air unit that sends each picture in strips. `joined`
  shows a picture when all of its strips are in it; with the lock also when its refresh is there, and a strip that is missing
  then leaves its rows as they were. `direct` writes each strip into the picture that the panel is showing, between two
  readings of its rows, and never enlarges: 1280x720 is then smaller on the panel than with `joined`. 1600x896 is never
  enlarged, in neither form nor as whole pictures.

**Neither has run on goggles.** On a PC, `test/lane-o-panel-*.sh` run the same code against a made-up panel
(`test/oipc_panel_fake.c`). That model is written from what fpvOS and OpenOFDM report; where the real panel differs from it, no
test here can tell.

## What can go wrong

The panel's timing must not stay changed when `oipc_view` ends: DJI's player then brings the panel to a standstill, and in the
end the goggles restart (reported by fpvOS). So before the first change `oipc_view` starts a second process, the guard, which
gives the panel its own timing back if the first one ends in any way without having done so.

What the guard cannot prevent:

- **Both are killed at once.** tinkerglass stops a mod with a signal and kills what is left 3 s later. The guard uses
  that time. A `kill -9` to both by hand does leave the timing. The next start of `oipc_view` mends it, with the setting
  on or off.
- **DJI's own video while the panel is locked.** Do not open the Album or a recording, do not link an aircraft.
- **A fault in DJI's driver.** Then the goggles restart by themselves. Nothing is written that lasts: after a restart the panel has
  its own timing.

## By hand: the panel's own timing again

```sh
tg dev shell "/vendor/tinkerglass/current/mods/openipc/bin/oipc_view panel-guard </dev/null; echo ended with \$?"
```

`ended with 0`: the panel reports 100 Hz and was seen to refresh at 100 Hz. Anything else: restart the goggles before any video
is played.

## The order

Stop at the first step that does not do what it says. Everything of [picture-test.md](picture-test.md), "Before the start",
holds here too, and its film has to play well with both settings off first. The programs are in
`/vendor/tinkerglass/current/mods/openipc/bin/`, here `$B`.

1. **The way back, before it is needed.** Run the command above while nothing plays. The picture goes dark for a moment and comes
   back. It has to end with 0.
2. **60 pictures a second.** This is the rate at which other mods have run the panel most.
   `OIPC_VIEW_PANEL_LOCK=1 $B/oipc_play -l 6 film.h265` with the film of 10 s. After some 13 s the picture goes dark once, for
   about 0.1 s, and the log says `panel: locked to the camera: 60.000 Hz`.
3. **The guard.** The same again, and once it is locked, from a second shell: `kill -9` with the process ID of `oipc_view -p`, not
   of `oipc_view panel-guard`. Within a second the picture goes dark once more, and DJI's menus are as always. Play something in the
   Album afterwards: that is what fails if the timing stayed.
4. **90 pictures a second**, with a film made with `r=90`, and `-r 90`.
5. **The camera**, with the setting `panel_lock` on. Look for how often it goes dark: see "set N times" below.
6. **Strips**, with the film of [picture-test.md](picture-test.md), "A film of pictures in strips", which has to play well first as its joined
   file without `-s`: `$B/oipc_play -l 6 -s 0,224,448,672 -r 360 strips.h265`. First as it is, then with `OIPC_VIEW_PANEL_LOCK=1`, then with
   `OIPC_VIEW_STRIPS_DIRECT=1`, then with both in front.
7. **Strips from the air unit** ([strips.md](strips.md)), if it sends them, with the settings in the same order.

## What the log says

Every 10 s and at the end, after the line that [picture-test.md](picture-test.md) describes:

```text
oipc_view: strips: 4, written into the shown picture, copied=3580 a_refresh_late=12 replaced=0 missing=0 raced=0 copy_ms=0.56
oipc_view: panel: locked at 90.421 Hz, camera 90.420, set 1 times, pictures=895 late=17 not_taken=0
```

With `direct` the second line has `pictures=0`: no picture is handed over, and the first line counts instead.

| Count | Meaning |
|---|---|
| `camera` | The rate measured from the pictures. It is not what is set on the air unit: 90 was seen to be 90.4 |
| `set N times` | How often the panel went dark to be set. Its clock and the camera's drift apart; more than once in 30 s does not happen |
| `late` | Pictures that were ready after their refresh: not shown, as the next one was there, or a refresh late. Some 2 in 100 `pictures` are meant to be |
| `not_taken` | The display took a picture one refresh later than meant. Near `pictures`: it wants them sooner. Try `FPVOS_PANEL_LEAD=1500` in the environment of `oipc_view` (us before the refresh; 500 by itself) |
| `a_refresh_late` | Strips that were written after the panel had read their rows. Only those rows are one picture old |
| `replaced` | Strips that were dropped because a newer one of the same rows came first |
| `missing` | Joined: strips that were not there in time or never came; the rows are those of the picture before |
| `raced` | Strips that were written while their rows were read, by the program's own clock: a torn line for one refresh. A few in an hour are a thread that was held up |
| `copy_ms` | What the 2D unit needs for a strip |

| Message | Meaning |
|---|---|
| `panel: the camera makes ... not locked` | Above 100, between 62.5 and 84.2, or below 57.5: nothing is changed, the picture goes on |
| `panel: no pictures with a steady rate for 10 s, not locked` | As it should be after the air unit is switched off |
| `panel: it still had the timing of a viewer that was killed` | At the start, whatever the setting: it has its own timing again |
| `panel: no guard process, left alone` | The guard did not start: nothing is changed |
| `panel: it does not refresh at the rate it was set to` | The driver said yes and the panel did not. It is set again, four times at most |
| `panel: not the one we know at 100 Hz: not locked` | Another firmware, or something has changed the panel before: nothing is changed. Run the command "by hand" and try once more |
| `panel: it cannot be set, not locked any more` | The driver refuses: the panel has its own timing, the picture goes on |
| `strips: no time to write one between two refreshes` | The 2D unit is too slow for `direct`: see `copy_ms`. Joined goes on by itself |
| `strips: the panel does not say when it refreshes` | The driver's call for it fails, so `direct` cannot know which rows are being read: joined goes on by itself |
| `strips: the 2D engine fails` | It copies nothing, so nothing is shown: strips are not possible at all |
| `strips: the 2D engine does not write into the picture on the panel` | The answer to steps 6 and 7: `direct` is not possible, joined goes on by itself |

**Stop, and run the command "by hand"**, if one of these appears:

- `panel: KEEPS OUR TIMING: restart the goggles before playing a video`, or `... and KEEPS IT: ...`;
- `panel: another program has set it, not locked any more`: something else uses the panel, find out what;
- the picture goes dark again and again, or stays dark;
- with `direct`, `raced=0` and yet torn lines at a strip's edge: the program is wrong about where the panel reads, so its counts
  are wrong too. Write down in which strip it is, and go back to `joined`.

If the picture is frozen with `direct` while `copied` counts up, the 2D unit writes and the panel shows another picture: go back to
`joined` as well.

`OIPC_VIEW_SLOW_ROWS=1` makes the panel's rows as slow as a camera's at 85 to 99 pictures a second. Nobody has ever tried that
timing; it is for after everything else works.
