# Pictures in strips: what the air unit has to send

To show the top of a picture before its bottom has been read from the camera, the air unit cuts each picture into strips
from top to bottom (four: quarters), codes each strip as soon as its rows are there, and sends it at once. This page is the
contract for that stream. The receiving side is `service/oipc_rtp.c` (puts the strips together from packets),
`service/oipc_join.c` (makes one H.265 stream of them, for one decoder) and `include/oipc_strips.h` (which rows go where).

**State.** No air unit sends this yet, and nothing of it has run on goggles. On a PC, `test/lane-o-join.sh` and
`test/lane-o-strips.sh` test it with streams of x265 and a software decoder. That DJI's decoder takes the joined stream is
**unverified**.

A stream without the extension below is taken as whole pictures, exactly as before.

## The strips

- H.265 only, 2 to 4 strips, each an encoder channel (a stream) of its own. All have the same width, height and encoder
  settings: their sequence parameter sets must be equal byte for byte.
- Neighbours share a few rows, so that the seam, in the middle of them, is away from the edge of both. The first row of every
  strip is even. The first strip begins at row 0, the last ends with the picture.

| Picture | Strip height | First rows | Seams (`oipc_strips_seam()`) |
|---|---|---|---|
| 1600x896 | 232 | 0, 222, 442, 664 | 226, 448, 668 |
| 1280x720 | 192 | 0, 176, 352, 528 | 184, 360, 536 |

  Whether an air unit's encoder can begin a cut at every even row is **unverified**.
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
00 00 00 de  01 ba 02 98                 first rows 0, 222, 442, 664
02 01 ...                                the payload, as in RFC 7798
```

## What the receiver does

- `oipc_rx -E` hands packets on as they arrive. Without it a hole holds back everything after it until the repair, so a loss in
  strip 0 delays the other three. A repaired packet then comes late, and once.
- A strip goes to the decoder when its last missing packet is there, also after later strips of the same picture. Once the same
  strip of a newer picture is whole, the older one is given up.
- Strip k of picture n becomes picture 4n + k of one stream (with four strips). Only headers change.
- After a lost strip the next picture of the same strip is decoded from the last one that came: it moves, with errors, until the
  strip's next keyframe. With `OIPC_VIEW_HOLD=1` the strip stands still until then. The other strips are not affected.
- When the number of strips or the rows change, `oipc_view` ends and is started again, as for a new picture size.
