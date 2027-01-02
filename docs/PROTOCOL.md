# Protocol

Everything runs over one UDP port, 48100 on the host. One message per datagram,
little-endian. The exact layouts are the structs in
[`client/src/proto.h`](../client/src/proto.h).

Every message starts with `"PM"`, a version byte (1) and a type byte.

## Finding and pairing

| Client | Host |
|---|---|
| `DISCOVER` (broadcast) | `ANNOUNCE`: name |
| `PAIR`: 128-bit random key, name; repeated | `PAIR_RESULT`: pending, accepted or refused |

The PIN is derived from the key (`SHA-256("pin" | key)`), so it is never sent.
Typing it on the PC proves that the key came from the console in front of you.
The host handles one pairing request at a time.

## Starting

| Client | Host |
|---|---|
| `HELLO`: client id (`SHA-256(key)`, 8 bytes), nonce | `CHALLENGE`: status, host nonce, app names |
| `START`: settings, HMAC-SHA256 over the host nonce and the message | `STARTED`: status, session id |

The session key is `HMAC(key, host nonce | client nonce)`. Both requests are
repeated until answered; the host answers a repeat without starting twice.

## Streaming

**Video**, host to client. Each frame is one MPEG-2 picture, split into
fragments of 1408 bytes. Requirements for the stream: I and P frame pictures
only, progressive, 4:2:0, sides divisible by 16, a sequence header on every I
picture. Each packet also carries the current rumble state, so a lost packet
never leaves a motor running.

Each video packet also has the picture's proportions (`aspect`, width times 1000
divided by height). The host always fills the whole frame, and the client adds
black bars if the TV needs them. 0 means "show as it is".

**Audio**, host to client. 5 ms of 48 kHz stereo 16-bit PCM. Never resent.
Silence is not sent.

Both have an Adler-32 checksum, because the PS2's network stack does not verify
UDP checksums.

**Input**, client to host, at every vertical blank (50 or 60 Hz). The complete
state of both controllers, so a lost message corrects itself. It doubles as the
keep-alive: the host ends the session after 5 seconds without one. A flag of each
controller tells whether its D-pad is to work as arrow keys instead.

Each video packet has the sequence number of the last `INPUT` that the host had
received when it took the picture (modulo 128, plus 128; 0 if unknown). The
client uses it to measure how long it takes until input becomes visible.

**Nack**, client to host. Lists missing fragments of the oldest incomplete
frame, or asks for a keyframe if a frame has been incomplete for 60 ms.

**Status**, host to client, in answer to every sixth `INPUT`. Repeats its
sequence number and buttons, and tells whether the virtual controllers work and
whether another program on the PC made arrow keys of the D-pad.
The client uses it for its input check and to measure the round trip.

**Report**, client to host. A line of text for the host's log, sent three times
with the same sequence number.

`START` has two flags. `FIT` says that the client understands `aspect`; a host
may otherwise draw the bars itself. `TEST` asks for the speed test picture
instead of the screen and starts no program.

`INPUT`, `NACK`, `REPORT` and `STOP` end with a truncated HMAC made with the session key
and carry a sequence number that must increase.

The host sends at 45 Mbps or less in bursts of 6 packets, since the PS2's
network chip has only 16 KB of receive buffer.
