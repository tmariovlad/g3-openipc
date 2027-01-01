# A test film on the goggles, without radio (`oipc_play`)

`oipc_play` plays a film from a file as if an air unit sent it: it starts `oipc_view`, sends the film to it as RTP on
loopback port 5600, and stops it at the end. It needs no key, no air unit and no radio, and it starts none, so it is the
first thing to try on new goggles: it answers whether decoder, screen and DJI's menus work with `oipc_view`.

**It has never run on goggles.** On a PC, `test/lane-o-play.sh` plays films through the real `oipc_view` with a fake decoder.

## Make a film

A bare H.264 or H.265 stream, at most 1920x1088, without B-frames (`-bf 0`), as air units send them. An .mp4 or .mkv is refused.

```sh
ffmpeg -f lavfi -i testsrc2=s=1280x720:r=60 -t 10 -pix_fmt yuv420p -c:v libx265 -b:v 4M -bf 0 -g 60 \
  -x265-params repeat-headers=1:open-gop=0 -f hevc film.h265
ffmpeg -f lavfi -i testsrc2=s=1280x720:r=60 -t 10 -pix_fmt yuv420p -c:v libx264 -profile:v main -b:v 4M -bf 0 -g 60 \
  -f h264 film.h264
```

`bash test/lane-o-play.sh film.h265 600` tries it on a PC first (600: the number of its pictures).

## A film of pictures in strips

[Pictures in strips](strips.md) go through the decoder as many small pictures. `tools/make_strip_film.py` makes such a film with
ffmpeg and checks it on the PC, with one software decoder. Without `--form` it is 1600x896 in four strips of 224 rows; `hd90x2` is
the same in two strips, `hd90s` has strips that share rows, and `704`, `704x2`, `720`, `480` and `480x3` are smaller pictures. 5 seconds unless `--seconds` says otherwise:

```sh
python3 tools/make_strip_film.py strips.h265
```

It prints the two commands to play what it wrote, each answering another question:

| File | Started with | Answers |
|---|---|---|
| `strips.joined.h265` | `-r 360` | Does DJI's decoder take the joined stream, and how fast? |
| `strips.h265` | `-s 0,224,448,672 -r 360` | The same with the packets of an air unit: does `oipc_view` put them together and join them in time? |

`-r` counts strips: 360 is 90 pictures a second, 400 is the most. `--late` lets some strips in the joined file come behind the next ones, as
after a repaired packet. `--keep-level` leaves the level of a single strip in its headers; with `-s`, `OIPC_VIEW_RATE=0` in front of the
command does the same. Try that if the decoder refuses the film. Whether DJI's decoder takes late strips is a question of its own
([strips.md](strips.md)), so play the film without `--late` first.

Without `-s` the strips are shown one after the other, as small pictures. With `-s` `oipc_view` puts each in its place, and the picture is whole;
[panel-lock.md](panel-lock.md) has the faster ways to do that. What counts is the last line with `pictures=` and `decoded=`, which have to be equal, with
`errors=0`, and with `-s` another line:

```text
oipc_view: strips=4 rows=896 given=5400 lost=0 late=0 waited=0 unusable=0
```

## Before the start

- tinkerglass runs (`tg start`): it hides DJI's home picture and gives it back.
- OpenIPC is switched off, and no other mod shows video.
- No aircraft is linked, no recording is open in the Album, and Real View is closed. DJI's video and ours at the same time were never tried.

## Play it

```sh
adb push film.h265 /data/local/tmp/
tg dev shell /vendor/tinkerglass/current/mods/openipc/bin/oipc_play /data/local/tmp/film.h265
```

It plays three times, 60 pictures a second, and its messages come when it has ended. `-r 30` is for a film of 30 pictures a second.
`-l 0` repeats it until Ctrl-C: only from `tg dev shell` without a command, since with one it waits two minutes at most.
In Git Bash, `export MSYS_NO_PATHCONV=1` first, or it changes the paths of the goggles.
`-n` sends only, to an `oipc_view` that runs already.

## What it says

At the end, and every 10 seconds, `oipc_view` writes a line; `oipc_play` writes how many pictures it sent. With a film of
600 pictures, all is well if both have the same number:

```text
oipc_play: sent pictures=1800 packets=11529 codec=H.265 in 30.1 s
oipc_view: packets=11529 other_streams=0 codec=H.265 size=1280x720 pictures=1800 refused=0 decoded=1800 ready=1800 skipped=0 errors=0
oipc_view: unread=0
```

These are counts. Whether the picture is right, only somebody who looks can tell: it moves evenly, has the right colours, and
DJI's menus still open over it.

| Message or count | Meaning |
|---|---|
| `port 5600 is in use` | OpenIPC is still switched on |
| `... has the video decoder open` | That program uses the decoder. If nothing of the list above is open, write down its name; `-f` starts anyway |
| `core.display gui_hide lease unavailable` | tinkerglass does not run, or Real View is open |
| `dlopen failed`, `missing ...` | DJI's library is not what `oipc_view` expects: another firmware |
| `packets=` and `unread=` together smaller than what was sent | The socket's buffer is too small for the time in which the decoder opens |
| `unread=` not 0, in the last line | So many packets still waited when `oipc_view` was told to end: it was held up, and no other count has them |
| `pictures=` counts up, `decoded=0` | The decoder gets the film and gives nothing back |
| `decoded=` counts up, nothing on the screen | The fault is behind the decoder: `ready=`, `errors=` |

Afterwards DJI's home picture has to be back, and these files gone:

```sh
tg dev shell ls /data/tinkerglass/run/display/       # neither gui_hide nor gui_hidden
```
