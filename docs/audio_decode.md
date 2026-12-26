# audio_decode

`audio_decode` is a pre-processing module for ASR requests:

```text
POST /v1/audio/transcriptions
client_encoded_audio_request -> core_wav_audio_request
```

It accepts WAV, MP3, FLAC, Ogg/Opus and WebM/Opus through JSON paths or
multipart uploads. The frontend decodes the compressed input to a temporary WAV
and forwards it to the existing ASR handler. WAV input passes through unchanged.

The audio format is detected from the file content first; the filename extension
is used only when the content is not recognized. A `.wav` file whose bytes are
MP4 or AAC is therefore treated as MP4 or AAC, and an `.ogg` file containing
Vorbis is treated as Ogg/Vorbis. The decoder uses the first Opus track in WebM
and skips video. Opus decodes at 48 kHz.

Vorbis, Ogg with a non-Opus codec, Matroska (`.mkv`, `.mka`), MP4/M4A/MOV/3GP,
raw ADTS AAC, AIFF, CAF and AMR are recognized but not decoded. By default they
are passed through to the core unchanged. Set
`AUDIOCPP_AUDIO_DECODE_REJECT_UNSUPPORTED_FORMATS` to reject them in the
frontend instead.

## Rejecting unsupported formats

```bash
AUDIOCPP_AUDIO_DECODE_REJECT_UNSUPPORTED_FORMATS=1 audiocpp_server ...
```

| Value | Meaning |
|---|---|
| `1`, `true`, `yes`, `on` | Reject unsupported or unrecognized audio input |
| unset, empty, `0`, `false`, `no`, `off` | Pass unsupported input through to the core (default) |

Values are case-insensitive and surrounding whitespace is ignored. Any other
value fails startup with an error naming the variable and the value.

When enabled, `POST /v1/audio/transcriptions` returns HTTP 400 with an
`invalid_request_error` response and does not call the core if the detected
format is not one of WAV, MP3, FLAC, Ogg/Opus or WebM/Opus. The message names the
detected format, or says the input is unrecognized when content and extension
do not identify a known format. Non-transcription routes, requests without an
audio reference and multipart requests without a `file` part are never rejected.

## Build

```bash
cmake -S . -B build/debug \
  -DCMAKE_BUILD_TYPE=Debug \
  -DAUDIOCPP_BUILD_SERVER_FRONTENDS=ON \
  -DAUDIOCPP_SERVER_FRONTENDS_DIR=/path/to/audio.cpp-server-frontends \
  -DAUDIOCPP_SERVER_FRONTEND_MODULES=audio_decode
```

`audio_decode` uses miniaudio for MP3 and FLAC, libopusfile for Ogg/Opus,
and Mozilla nestegg with libopus for WebM/Opus.
All decoder sources are vendored. No system codecs or FFmpeg are required.

## Open WebUI

Open WebUI can forward browser recordings in WebM/Opus directly to the
transcription endpoint when the server includes `audio_decode`. This also
works with slim clients that omit FFmpeg. Send the complete recording in
one request. Individual MediaRecorder chunks may lack the WebM header.

## Request

Multipart upload:

```bash
curl http://127.0.0.1:8080/v1/audio/transcriptions \
  -F model=qwen3-asr \
  -F file=@speech.ogg
```

JSON path:

```json
{
  "model": "qwen3-asr",
  "file": "speech.flac"
}
```
