# audio_decode

`audio_decode` is a pre-processing module for ASR requests:

```text
POST /v1/audio/transcriptions
client_encoded_audio_request -> core_wav_audio_request
```

It accepts WAV, MP3, FLAC, Ogg/Opus and WebM/Opus through JSON paths or multipart
uploads. The frontend decodes the compressed input to a temporary WAV and
forwards it to the existing ASR handler. WAV input passes through unchanged.

The format is detected from the file content first; the filename extension is
used only when the content is not recognized. The decoder uses the first Opus
track in WebM and skips video. Opus decodes at 48 kHz.

Ogg/Vorbis, other Ogg codecs, Matroska, MP4/M4A/MOV/3GP, raw ADTS AAC, AIFF, CAF
and AMR are recognized but not decoded. By default they pass through to the core
unchanged.

## Configuration

Pre-processing modules read environment variables once at server startup:

| Variable | Default | Meaning |
|---|---|---|
| `AUDIOCPP_AUDIO_DECODE_REJECT_UNSUPPORTED_FORMATS` | off | If truthy, `POST /v1/audio/transcriptions` rejects unsupported or unrecognized audio input with `400` `invalid_request_error` before the core handler. |

Truthy values are `1`, `true`, `yes` and `on`; falsy values are `0`, `false`,
`no` and `off`. Values are trimmed and case-insensitive; anything else stops the
server at startup. The error names the detected format, or says the input is
unrecognized when content and extension do not identify a known format. The
supported input formats are WAV, MP3, FLAC, Ogg/Opus and WebM/Opus.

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
