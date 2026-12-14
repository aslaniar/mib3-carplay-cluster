# Path B wire format

What the Arteon cluster ECU accepts on its video group, why each field is what it
is, and which measurements established it. `src/sender/mib3clusterstream.c`
implements this document; the code carries only short mechanism notes and points
here.

## The container

The unit's own `multi-screen-server` publishes the cluster surface as H.264 inside
MPEG-2 transport stream inside RTP over UDP/IPv6 multicast. Path B produces the
same container from the phone's decoded access units. The reference implementation
is the unit's binary:

    R8830L_ROOTFS/lge/app_ro/graphics/multi-display/multi-screen-server

`TransportStream::process @0x1e9d0`, `getProgramAssociationTable @0x1df40`,
`getProgramMapTable @0x1e0b8`, `getStreamPacket @0x1e3b0`, RTP header build at
`0x1ea8c..0x1eb18`. Everything below was read out of that binary and then
confirmed against captures of the live stream.

One UDP datagram is:

    12-byte RTP header | N x 188-byte TS packets

The unit sends N = 6 (1140 bytes). Path B defaults to the same and allows
`--pkts-per-dgram` up to 32.

## RTP header

    byte 0      0x80          version 2
    byte 1      0x21          marker 0, payload type 33 (MPEG-2 TS, RFC 2250)
    bytes 2-3   sequence      starts at 0, big endian, increments per datagram
    bytes 4-7   timestamp     90 kHz transport clock, big endian
    bytes 8-11  SSRC          100000 (0x000186A0), big endian

**What the timestamp means depends on the encapsulation.** RFC 2250 defines two and
gives the RTP timestamp a different job in each:

- **section 3, a raw elementary stream** — there is no PES header, so the RTP
  timestamp has to carry the picture's presentation time;
- **section 2, an MPEG transport stream** — this stream. The PES header already
  carries the PTS, so the RTP timestamp is "the target transmission time of the
  first byte of the packet payload", from a 90 kHz clock synchronised to the PCR.
  The RFC says explicitly that it is "not considered to be the media display or
  presentation timestamp".

This stream satisfies section 2 by construction. The PCR is set from the same
90 kHz value as the PES PTS, and a unit is transmitted at the start of its slot, so

    PCR == PTS == the instant transmission starts

and a 90 kHz clock synchronised to the PCR is numerically the PTS. **That identity
is a design decision to be preserved, not a coincidence.** If the PCR is ever given
a clock of its own, the RTP timestamp must be computed from the transmission clock
rather than from the PTS, or it silently stops meaning what section 2 says.

The field was once `now_ms()`, which advanced it in milliseconds while every other
clock in the stream advanced at 90 kHz. A live capture showed it advancing 9801
units over 9.80 s of wall time — one per millisecond — while the PES clock in the
same datagrams advanced 8.82 s. Read as a 90 kHz clock that is ninety times slower
than real time, so a receiver sizing its jitter buffer from RTP timestamps was told
the stream ran at a ninetieth of its rate while the PCR said something else again.

### The marker bit is never set, deliberately

RFC 2250 section 2 asks for the marker bit to be 1 whenever the timestamp is
discontinuous, "such as when a sender switches from one data source to another".
The media clock here is kept monotonic across a shim reconnect, a port rebind and a
looped file, so there is no discontinuity to declare and the bit stays 0.

If that changes — in particular if a rebind ever re-anchors the slot clock to wall
time — the first unit after the re-anchor must set the marker bit, so that a
receiver's clock phase detector ignores the step instead of chasing it.

## PAT

PID 0, present in every PSI burst.

    table_id                 0x00
    section_length           0x0D
    transport_stream_id      100
    version/current_next      0xDB
    section_number/last      0x00 0x00
    program_number           0x0001
    program_map_PID          PMT PID (default 1000), top three bits 0xE0
    CRC32/MPEG                over the section

PMT, PID 1000:

    table_id                 0x02
    section_length           0x12
    program_number           0x0001
    version/current_next      0xC3
    section_number/last      0x00 0x00
    PCR_PID                  17 (default), top three bits 0xE0
    program_info_length      0x0000
    stream_type              0x1B   (H.264/AVC)
    elementary_PID           17 (default), top three bits 0xE0
    ES_info_length           0x0000
    CRC32/MPEG

Both are emitted right after the pointer field, then padded with 0xFF payload
stuffing. PSI is re-emitted **every 500 ms** and immediately at the head of a fresh
connection or a new bind, so a receiver that missed the tables re-acquires without
a stream restart.

## Video PES

PID 17, PUSI set on the first TS packet of each access unit:

    00 00 01 E0      start code, stream id 0xE0
    00 00            PES packet length (0 = unbounded, correct for video)
    80 80 05         flags, PTS-only header
    <PTS: 5 bytes>   PTS/DTS encoding, marker bits 0x21 / 0x01

The PTS is the media clock in 90 kHz ticks. Every datagram of one access unit
carries that unit's PTS in the RTP header as well.

## PCR cadence and the random access indicator

Both were measured against the unit's own capture rather than inferred.

**PCR is not per access unit.** In one capture of 81 access units, 73 carried a
PCR and 8 did not: roughly a 90 ms cadence. Path B reproduces that with a 90 ms
interval, and an access unit that gets no PCR still carries a one-byte adaptation
field to hold the indicator below.

**The random access indicator is on every access unit.** The unit's stream sets it
on all 81; the distribution of adaptation-field shapes was

    73 x  afb=7, flags=0x50   (RAI + PCR)
     8 x  afb=1, flags=0x40   (RAI only)

Path B originally emitted 50 of 50 with `flags=0x10` (PCR only, no RAI), which was
the last systematic wire difference after framing, boundaries, pacing and the
clock were fixed. The symptom was specific and expensive to diagnose: this ECU
painted only the pictures that flushed its decoder anyway. An all-I stream animated
smoothly at 30 fps; a keyframe-every-10 stream painted about once a second; the
phone's stream, with roughly one IDR per 88 s, painted once. RAI is the demuxer's
"a presentable picture starts here" marker.

## The 183-byte trap

TS payload capacity depends on the adaptation field:

    afc=01, no adaptation field   payload starts at 4, capacity 184,
                                  and must occupy all of it
    afc=11 with LEN               payload starts at 5+LEN, capacity 183-LEN

A payload of exactly **183 bytes has no legal encoding**: the plain form needs 184,
and the adaptation-field form spends a byte on the field and has 182 left. The
earlier code computed an adaptation length of 183-183 = 0, forced it to 1, and then
copied 183 bytes at offset 6 of a 188-byte array, one byte past the end, with the
last payload byte dropped by the packet copy. Every access unit whose length left a
183-byte tail lost its final byte. The rule that makes it impossible is: 182 plus a
one-byte adaptation field.

## Access units end on a datagram boundary

In the unit's own capture 16 of 1586 datagrams carry the tail of one access unit and
the head of the next, and those are the PSI insertions; the last datagram of a unit
is padded with null packets (PID 0x1FFF). Path B straddled 1669 of 8948 and padded
nothing, so an access unit whose packet count was not a multiple of six left its
tail buffered until the next unit arrived. With a static map that is most frames: the
last picture of every burst sat incomplete on the wire for up to the length of the
silence, 600-840 ms.

Each access unit is therefore padded to the datagram boundary with null packets and
flushed. Same units, same order, same rate; every unit completes on the wire the
moment it is emitted.

Null packet payload is not part of the format: the unit's own padding comes from a
reused buffer and showed 206 distinct payloads in one capture. Path B writes 0xFF
because the byte-exact tests need determinism.

## What "correct" is proved by

`tests/run_clusterstream_bench.sh` re-parses the output independently
(`tools/cluster_rtp_ts.py`): RTP payload type 33, SSRC 100000, PAT/PMT fields,
transport stream id 100, PMT PID 1000, PCR and ES PID 17, stream type 0x1B, monotone
PTS, continuous continuity counters, correct CRC32. It also requires the reassembled
elementary stream to be **byte-identical** to the input, and, where `tshark` is
available, an independent dissector to agree.

The live accumulator's own capture remains the only oracle for "same container as
the unit" — that is what `--probe` exists for.

## References

- IETF RFC 2250, *RTP Payload Format for MPEG1/MPEG2 Video* — section 2 (system
  and transport streams) defines the RTP timestamp as a transmission-time clock
  tied to the PCR, and the marker-bit rule; section 3 covers raw elementary
  streams, where the timestamp is the presentation time.
- ISO/IEC 13818-1, *Generic coding of moving pictures and associated audio —
  systems*: the system time clock, PCR at 27 MHz resolution, PTS/DTS at 90 kHz,
  and clock recovery at the receiver.
- IEEE 1722 (AVTP) and IEEE 802.1AS (gPTP): the automotive pattern in which the
  sender stamps a presentation time against a network-wide clock instead of the
  receiver inferring one.
- AUTOSAR Foundation R24-11, *Requirements on IEEE1722* (doc ID 1092), for the
  definitions of AVTP presentation time and of media clock provider/consumer.
- Apple WWDC 2016 session 722, *Developing CarPlay Systems, Part 1*, for the
  car-side decoder requirements (H.264 High Profile 3.1, 30 Hz with 60 Hz
  recommended).

