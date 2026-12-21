# Walkie-Salties relay protocol, version 1

A walkie opens one WebSocket to the relay and keeps it open. Text messages are JSON and carry
control. Binary messages carry audio. Only one walkie talks at a time in each channel.

## Connecting

`GET /ws` with the header `Authorization: Bearer <token>`. Each device has its own token.

- Wrong or missing token: HTTP 401, and the WebSocket never opens.
- A device can have one connection. A new one closes the old one with code 4000, so a walkie that
  lost its WiFi can reconnect straight away.

The server pings every 25 s. The WebSocket library must answer pings, which is standard behaviour.

**Reconnecting:** retry forever. Wait 1 s, then 2, 4, 8, up to 30 s, with some randomness added. After
close code 4000 wait 30 s, because another device is using the same token.

## Messages from the server

| Message | Meaning |
|---|---|
| `{"type":"welcome","id","name","channel","max_talk_s","speaker","peers":[...]}` | First message after connecting. `speaker` is the id of whoever is talking, or `null`. |
| `{"type":"presence","peers":[{"id","name","online"}]}` | Someone came or went. Always the full list. |
| `{"type":"granted"}` | You can talk now. |
| `{"type":"busy","speaker":"<id>"}` | Someone else is talking. |
| `{"type":"revoked","reason":"too_long"}` | Your turn was ended. Reasons: `too_long`, `silent`. |
| `{"type":"talking","id":"<id>"}` | Someone else started. Their audio follows. |
| `{"type":"idle"}` | They stopped. The channel is free. |
| `{"type":"error","reason":"..."}` | Your last message wasn't understood. |

`peers` lists the other devices in your channel, online or not, always in the same order. With five
walkies that is four peers: one for each red LED.

Ignore message types and fields you don't know, so the protocol can grow.

## Messages to the server

| Message | Meaning |
|---|---|
| `{"type":"talk"}` | Button pressed: ask to talk. Answered with `granted` or `busy`. |
| `{"type":"release"}` | Button released. |

## Talking

1. Send `talk`. Wait for `granted`.
2. Send audio frames. Frames sent without the grant are thrown away.
3. Send `release`.

The server ends your turn after `max_talk_s` seconds (`too_long`), or after 3 s without an audio
frame (`silent`).

**The talk button latches**, so it can stay pressed for hours. After `revoked` or `busy`, don't send
`talk` again until the button has been released and pressed again. Otherwise one forgotten button
blocks the channel for everyone.

## Audio frames

One binary message per frame, 40 ms of 16 kHz mono audio each.

| Bytes | Field | Value |
|---|---|---|
| 0 | codec | 1 = IMA ADPCM, 2 = 16-bit PCM |
| 1 | flags | 0 |
| 2-3 | sequence | Counts up by 1 per frame, wraps at 65535. Little-endian. |
| 4... | payload | See below |

- **Codec 1, IMA ADPCM** (normal use, about 66 kbit/s): predictor (int16, little-endian), step index
  (uint8), one zero byte, then 320 bytes of 4-bit samples, low nibble first. Every frame carries its
  own predictor and index, so a lost frame doesn't damage the next one.
- **Codec 2, PCM** (for testing, about 257 kbit/s): 640 little-endian int16 samples.

The relay checks the header and size (at most 1500 bytes) and passes the frame on unchanged. It doesn't
decode or store audio.

**Receiving:** audio comes over TCP, so it arrives in order but in bursts. Buffer about 100-200 ms before
playing. Gaps in the sequence mean the relay dropped frames, which it does when a walkie's connection
falls more than 1 s behind.

## Limits

| Limit | Value | What happens |
|---|---|---|
| Message size | 2048 bytes | Connection closed (1009) |
| Audio rate | 40 kB/s, 80 kB burst | Extra frames are dropped |
| Control messages | 10/s, burst of 30 | Connection closed (1008) |

## Health check

`GET /healthz` returns `{"status":"ok","version":"...","connected":<count>}`. It needs no token.

## Admin page

`GET /admin` is a page for the owner, not for walkies. It needs a Cloudflare Access login and answers 503
when the server has not been set up for one. Its data comes from `GET /admin/api/status`. See the README.

`GET /admin/api/listen?channel=<name>` is a WebSocket that only listens. It needs the same login, and an `Origin`
header that matches the host. The first message is `{"type":"listening","channel","speaker"}`. After that come the
channel's `talking` and `idle` messages and its audio frames, unchanged. Listeners don't appear in `peers`. Sending
anything closes the connection, and close code 4001 means the login ran out.
