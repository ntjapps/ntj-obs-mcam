# Network picture: a picture with transparency over the network

This is the protocol that the source "NTJ Network Picture (transparent)" reads. It carries a still or slowly changing picture with transparency, for example the words of a song, from one program to another in the same network. It is open: any program may send or receive it, and nothing here belongs to this plugin or to one sender.

It is made for words, titles and other flat pictures. Only what changed is sent, without loss. A film over the whole picture takes far too much network this way; send that over NDI or WHIP.

In short: a WebSocket, a few small JSON messages, and PNG pictures with 20 bytes in front.

## Connection

- The receiver opens a WebSocket (RFC 6455, version 13) to the address that the sender shows: `ws://<address>:<port>/<path>`. Without a port it is 80. There is no encrypted form.
- **The path is the key.** It holds a long random part, and whoever has it can see the picture. So a receiver keeps it out of logs and messages, and a sender can withdraw it by making a new one.
- `Host` is the numeric address and the port that the receiver connects to. A receiver that was given a name looks it up first. (A sender may refuse names, so that no web site can point a name at it.)
- The receiver is no web page and sends no `Origin`. A sender may refuse a request that has one.
- No extensions (no compression) and no subprotocol are offered. The PNG is compressed already.
- One TCP connection is used for one request. After any answer other than 101 the receiver closes it.

| Answer | Meaning |
|---|---|
| 101 | Welcome |
| 404 | Nothing is sent at this path: it is wrong, or it was withdrawn |
| 503 | No room for another receiver now |
| another | Refused, for example because of `Host`, `Origin` or the network that the receiver is in |

Frames follow RFC 6455: the receiver masks its frames, the sender does not. A message may come in several frames. A ping is answered with a pong. Either side may send a close frame; the receiver answers it and ends the connection.

## From the sender

Text messages are JSON objects. **A message that is not known is ignored, and so is a field that is not known**, so that both sides can learn new things.

| Message | When |
|---|---|
| `{"hello":1,"width":1920,"height":1080}` | First of all, and again when the size changes. `hello` is the version of this protocol. |
| `{"alive":7}` | Every second. The number is of no importance. |
| a picture (binary) | When something changed |

- A receiver that sees a higher `hello` than it knows says that it is too old, and ends the connection.
- A new size makes the old picture worthless: the receiver clears it, and the next picture is a whole one.
- The sender also sends a WebSocket ping, at least every few seconds.

### A picture

A binary message: a head of 20 bytes, then a PNG. Numbers are little endian.

| Offset | Size | Meaning |
|---|---|---|
| 0 | 4 | `RVPW` in ASCII. A binary message that starts with something else is ignored. |
| 4 | 2 | Version of this head: 1 |
| 6 | 2 | Flags. Bit 0: a whole picture, so clear everything before it is drawn. Other bits: ignored. |
| 8 | 4 | Number of the picture, one more with each |
| 12 | 2 | x, from the left |
| 14 | 2 | y, from the top |
| 16 | 2 | Width |
| 18 | 2 | Height |
| 20 | to the end | The PNG, exactly of that width and height |

- The rectangle lies inside the picture that `hello` told, and neither side of it is 0.
- The PNG has 8 bits for each of red, green, blue and alpha, and is not interlaced. This plugin also takes one without alpha. Colours are **straight** (not multiplied by the alpha), as PNG demands, and are sRGB.
- The pixels of the rectangle **replace** what was there, the transparency included. They are not drawn over it. A rectangle of transparent pixels clears.
- **The first picture of a connection is whole**, and so is the first after a new size. Later ones may be parts.
- A sender that has no picture yet sends none. The receiver then shows nothing.
- To show nothing, send a whole transparent picture. Ending the connection is no way to clear: it can also be a fault, so the picture stays for up to 3 seconds.

How the sender means its colours: mixed by the numbers, as drawing programs do (`result = colour * alpha + below * (1 - alpha)` on sRGB values), and not as light.

### Limits

Neither side of a picture is over 4096, and it has at most 4096 x 2304 pixels. A picture message is not larger than the head, plus the uncompressed pixels, plus what PNG needs around them. A receiver ends the connection when more is announced, before it takes memory for it.

The packed data of a PNG may consist of many blocks, but this plugin refuses it as damaged above 16384 blocks plus one for each 1024 unpacked bytes. No packer comes near that; a message full of empty blocks would only cost time.

## From the receiver

| Message | When |
|---|---|
| `{"page":1,"width":1920,"height":1080,"h264":false}` | Once, after the connection is made. `page` is the version of this protocol. `width` and `height` are the size at which the receiver shows the picture, 0 when it does not know; they are a hint. `h264` says whether it could also take H.264. This plugin cannot. |
| `{"shown":12}` | When the picture with this number was taken over. It stands for all pictures before it, too. |

`shown` keeps the sender from sending faster than the receiver works: a sender has only a few pictures under way that were not confirmed (two are enough), and then waits. What changes meanwhile it puts together into the next picture. So a slow network gives fewer pictures, and never old ones.

No message from the receiver is over 4096 bytes.

## Silence

- **The receiver clears its picture when nothing at all came for 3 seconds.** Every byte counts, also half a picture on a slow network. Words that stay on the screen after the sender has gone are worse than none.
- The sender lets a receiver go after 20 seconds in which nothing came from it, no pong and no `shown`, or in which a picture stayed without its `shown`.
- After a broken connection the receiver tries again by itself, with growing pauses so that it is no burden. The old picture may stay until the new connection brings its whole one, but never longer than the 3 seconds. A picture that the new connection does not send must not stay either, even when `alive` comes.

## What this plugin does with it

| | |
|---|---|
| Pauses between tries | 0.5, 1, 2, 4, 7, then 10 seconds. After a connection that went well for 3 seconds they start again at the shortest. |
| Waiting | 5 seconds for the connection, 5 for the answer, 5 for the first `hello` |
| Old pictures | A picture that was cleared by silence, or that belongs to another address, is never drawn again. The new one counts as shown only when it is on the graphics card. |
| Damaged data | Ends the connection, so that a whole picture comes. This is anything that cannot be read, lies outside the picture, is larger than allowed, or is a part before a whole picture. |
| `shown` | When OBS has taken the picture, at most one for each picture that OBS makes. Also while no scene shows the source, see below. |
| Memory for each source | One message, one unpacked picture that waits, and on the graphics card the picture and a part of it. At 1920x1080 that is about 8 MB each, at most. |

**Not shown in a scene:** the source stays connected and up to date. So a cut to it shows the right words at once, and not those of a moment ago. When nothing changes this costs a few bytes a second.

### Drawing

Checked in the source of OBS 33.0.3:

- OBS can only write a whole texture from memory (Direct3D 11 throws the old content away). So a changed part is written to a small texture, and the graphics card copies it into the picture. All of that happens in `video_tick`, on OBS's graphics thread, which OBS also calls for sources that are hidden. Unpacking and the network are on a thread of their own.
- The texture holds colours that were multiplied by the alpha, or scaling would give dark rims.
- The source does not set `OBS_SOURCE_SRGB`. OBS then mixes it by the numbers, as the sender means it. Otherwise shadows would come out too light: half a black shadow on white gives 128 by the numbers and 188 as light.
- With a 10-bit or HDR canvas OBS's target holds light, so mixing as light is the only way. The source then turns the straight colours into light first, and white gets the brightness that is set for SDR white in OBS.
- When OBS first draws the source into a texture of its own (crop, scale filter, another blending mode, a show or hide transition, a filter, a scene inside a scene), it mixes that texture as light. For an item, "Blending Method: SRGB Off" in its menu prevents this.
- OBS's Metal renderer (macOS, an experimental choice in its settings) refuses to copy a part that touches the right or lower edge of a texture. There the picture gets one spare transparent row and column that are never drawn.
- After a loss of the graphics card (Windows) the connection is made anew, which brings a whole picture.
- When the graphics card has no room for a part, the source shows nothing rather than an old picture, and makes a new connection for a whole one, at most every 5 seconds.
- No library was added. OBS's own picture reader takes only files and lets FFmpeg guess their kind, and OBS does not hand out its WebSocket code. The few hundred lines for PNG, inflate and WebSocket are in `src/netpicture/`, with tests on damaged input.
