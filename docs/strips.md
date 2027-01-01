# Pictures in strips: what the air unit has to send

To show the top of a picture before its bottom has been read from the camera, the air unit cuts each picture into strips
from top to bottom (four: quarters), codes each strip as soon as its rows are there, and sends it at once. This page is the
contract for that stream. The receiving side is `service/oipc_rtp.c` (puts the strips together from packets),
`service/oipc_join.c` (makes one H.265 stream of them, for one decoder) and `include/oipc_strips.h` (which rows go where).

**State.** No air unit sends this yet, and nothing of it has run on goggles. On a PC, `test/lane-o-join.sh` and
`test/lane-o-strips.sh` test it with streams of x265 and a software decoder. `tools/make_strip_film.py`
makes a film of strips to try on goggles ([picture-test.md](picture-test.md)). That DJI's decoder takes the joined stream is
**unverified**.

A stream without the extension below is taken as whole pictures, exactly as before.

## The strips

- H.265 only, 2 to 4 strips, each an encoder channel (a stream) of its own. All have the same width, height and encoder
  settings: their sequence parameter sets must be equal byte for byte. Strips of unequal height are refused, with a message: one decoder
  takes one size. So are strips that make up more than 1088 rows, the most that a whole picture may have.
- Neighbours need not share rows. They can, and how many can differ from seam to seam; the seam is then in the middle of the shared rows,
  away from the edge of both. Shared rows are coded twice, so the main form has none. The first row of every strip is even. The first
  strip begins at row 0, the last ends with the picture.
- An air unit with an SSC338Q is stricter: its encoder's driver takes strips of at least 128 rows, of even height, that begin
  at a multiple of 16 (read in the driver, **not tried**). The sizes below keep to that.
- The encoder may code more rows than a strip has, up to whole coding blocks: 240 rows are 256 if its smallest blocks are 32 high. Its
  SPS then cuts off the rest at the bottom (conformance window). Nothing may be cut off at the top or on the left.

| Picture | Strip height | First rows | Shared rows | Seams (`oipc_strips_seam()`) |
|---|---|---|---|---|
| **1600x896** | 224 | 0, 224, 448, 672 | none | 224, 448, 672 |
| 1600x896, two strips | 448 | 0, 448 | none | 448 |
| 1600x896 | 240 | 0, 208, 432, 656 | 32, 16, 16 | 224, 440, 664 |
| 1280x704 | 176 | 0, 176, 352, 528 | none | 176, 352, 528 |
| 1280x704, two strips | 352 | 0, 352 | none | 352 |
| 672 rows, two strips | 336 | 0, 336 | none | 336 |
| 640 rows | 160 | 0, 160, 320, 480 | none | 160, 320, 480 |
| 1280x720 | 192 | 0, 176, 352, 528 | 16, 16, 16 | 184, 360, 536 |
| 640x480 | 128 | 0, 112, 224, 352 | 16, 16, 0 | 120, 232, 352 |
| 640x480 | 160 | 0, 160, 320 | none | 160, 320 |

  A quarter of 720 rows is 180, which is no multiple of 16: four equal strips only make up this picture if they share rows. That is the
  costlier form: in the films measured, shared rows cost more bit rate than they save. 704 rows need none.

- One reference, the picture before. No B pictures, weighted prediction, long-term references, tiles, or entry points in the
  slice header (wavefront). Several slices per strip are allowed. A stream that breaks this is refused, not shown wrongly.
- Every strip needs keyframes at regular intervals, since the goggles cannot ask for one; best at a different time for each
  strip, so that their bytes do not pile up. VPS, SPS and PPS go in front of every keyframe, in the same strip of the same
  picture. Nothing is shown before the first keyframe of strip 0.

## RTP

As before (RFC 7798, one SSRC and one sequence for all), with these rules:

- The strips of a picture go out one after the other, from the top, with the same time stamp. A strip begins with a new packet.
- **The marker bit is only on the last packet of the last strip.** `wfb_tx` closes its repair block there; a block for each
  strip would cost a repair packet for each.
- **If the last strip will not come, a packet without payload carries the marker in its place** ("the closing packet", below), sent as
  soon as the sender knows. Without it the block stays open, and a loss in the other strips is repaired much later. After it nothing more of that
  picture may be sent. It is not needed if another strip than the last is missing, or if nothing of the picture was sent.
- **A strip that was coded but not sent needs a keyframe:** the strip's next picture is made from one that nobody received. The sender asks
  the encoder for one, for that strip only, and not so often that the keyframes themselves make strips late.
- **The extension is frozen.** Other receivers than this one, and air units, are written against it, so no byte of it may change its meaning;
  another layout needs another version number. `test/oipc_rtp_strips_test.c` pins the bytes of the example below.
- Every packet has the header extension (RFC 3550, 5.3.1): the X bit is set, and after the 12 bytes of the header follow 20 bytes,
  numbers with the high byte first:

| Byte | Content |
|---|---|
| 0-1 | `51 53` |
| 2-3 | `00 04`: four words of 32 bits follow |
| 4 | high four bits: version, 1. Low four bits: how many strips a picture has, 1 to 4 |
| 5 | high four bits: this strip, 0 at the top. Bit `02`: this is the strip's last packet. All others 0 |
| 6-7 | which packet of the strip this is, from 0 |
| 8-9 | picture number, the same in all its strips. Up by one for every picture **read from the camera**, also when a strip or the whole picture is not sent. After 65535 comes 0 |
| 10-11 | rows of the whole picture |
| 12-19 | first row of strip 0, 1, 2 and 3; 0 for those there are not |

The packet's index makes a strip independent of its neighbours: one packet of it is enough to know where it begins, and the
packet marked last says where it ends. The picture number shows that a strip is missing even if none of its packets came.

The 20 bytes come out of the payload: a packet must not get longer than what is sent today. At 1400 bytes this is 1.4 %.

Example: picture 7, strip 2 of four, its first and only packet, 1600x896:

```text
90 60 12 34  00 01 5f 90  aa bb cc dd    RTP header with the X bit, no marker
51 53 00 04  14 22 00 00  00 07 03 80    version 1, 4 strips; strip 2, last; packet 0; picture 7, 896 rows
00 00 00 e0  01 c0 02 a0                 first rows 0, 224, 448, 672
02 01 ...                                the payload, as in RFC 7798
```

The closing packet of the same picture, if strip 3 is missing. It is an ordinary packet of 32 bytes with the next sequence number, the picture's time
stamp, the marker, the missing strip's number, packet 0, and the bit for the strip's last packet **not** set:

```text
90 e0 12 35  00 01 5f 90  aa bb cc dd    RTP header with the X bit and the marker
51 53 00 04  14 30 00 00  00 07 03 80    version 1, 4 strips; strip 3, not last; packet 0; picture 7, 896 rows
00 00 00 e0  01 c0 02 a0                 first rows 0, 224, 448, 672
```

**A packet without payload says nothing about a strip: a receiver drops it,** whatever its extension says. Its sequence number counts
as received.

## What the receiver does

- `oipc_rx` hands packets with this extension, if it says 2 to 4 strips, on as they arrive. All others it gives in order, as `wfb_rx` does: there a
  hole holds back everything after it until the repair, so a loss in strip 0 would delay the other three. A repaired packet comes late, and once.
  (`oipc_rx -E` does this with every packet. It is not for whole pictures: `oipc_view` does not sort those, and loses each that was repaired.)
- A strip goes to the decoder when its last missing packet is there, also after later strips of the same picture.
- With few packets a picture, the repair comes when the same strip of the next picture is already whole. That one waits for it, since
  it is decoded from the one that is missing; the other strips go on. It waits while the repair can still come: until the packet with the number k above the missing
  one, because a repair block has k data packets (`-k` of `wfb_tx`) and its repair comes before the next block. If the packets stop it
  waits 50 ms, and longer in proportion if k is more than 8 (75 ms for 12).
- The air unit's k depends on its mode (4, 8, 9 and 12 are known) and can change in flight. `oipc_rx` reads it in the session packet and tells `oipc_view`, on the
  port of the video: a datagram of 8 bytes, `OIPCFEC` and k as one byte. It comes in front of the first packet of a strip after each new session, and again every
  quarter of a second, for a viewer that was started later. Its first two bits are not those of RTP version 2, so a receiver of RTP drops it. It is sent only if the stream
  has strips: of whole pictures, `oipc_rx` gives exactly what `wfb_rx` gives. `oipc_view` takes 1 to 64 and ignores all else. Until it is told it takes 12, the
  largest of the known ones: too large only delays the strip after a real loss, too small loses strips that were repaired.
- `OIPC_VIEW_FEC_K` sets k by hand, up to 64; then what `oipc_rx` tells is ignored. 0 is no wait. `oipc_play` sets 0, as nothing is repaired there.
- So a real loss costs its strip, and can delay the next one in the same place by up to k packets. Once a newer strip of that place went to the decoder, an older one is given up.
- The joined stream begins with a keyframe of strip 0. If a packet of the very first one has to be repaired, keyframes of other strips can come before it:
  those strips are not shown until their next keyframe.
- Strip k of picture n becomes picture 4n + k of one stream (with four strips). Only headers change.
- The joined stream has as many times the pictures of a strip's as there are strips, so its VPS and SPS state a higher level: the lowest one
  for that many samples a second, if the strip's own is not higher, and a buffer of five pictures. Four strips of 1600x224 at 90 pictures a second
  are 129.0 million samples: level 4.1, which ends at 133.7 million. Of 240 rows they are 138.2 million: level 5. The receiver is not told the camera's rate and assumes 120, which is
  level 5 in both cases; `OIPC_VIEW_RATE=90` says another (`oipc_play` sets it from `-r`), and `OIPC_VIEW_RATE=0` leaves the level as it came. The level's limit on the bit rate is not looked at.
- A strip that comes behind later ones keeps its number, so the decoder gets a picture with a lower order count than the one
  before. It has to give pictures back in the order it gets them, although the stream says that none is out of order. FFmpeg does, every
  picture right; `oipc_view` starts DJI's decoder in that mode, but what it does then is **unverified**.
- After a lost strip the next picture of the same strip is decoded from the last one that came: it moves, with errors, until the
  strip's next keyframe. With `OIPC_VIEW_HOLD=1` the strip stands still until then. The other strips are not affected.
- When the number of strips or the rows change, `oipc_view` ends and is started again, as for a new picture size.
