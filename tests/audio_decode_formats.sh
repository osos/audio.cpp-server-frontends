#!/usr/bin/env bash
# Black-box format checks for the audio_decode frontend.
#
# Run against a server started with
# AUDIOCPP_AUDIO_DECODE_REJECT_UNSUPPORTED_FORMATS=1 and no model matching
# "audio-decode-format-test-model":
#
#   BASE_URL=http://127.0.0.1:8080 ./tests/audio_decode_formats.sh
#
# To also check the default pass-through behavior, point BASE_URL_FLAG_OFF at a
# server started without the flag:
#
#   BASE_URL_FLAG_OFF=http://127.0.0.1:8081 ./tests/audio_decode_formats.sh
set -u

BASE_URL="${BASE_URL:-http://127.0.0.1:8080}"
BASE_URL_FLAG_OFF="${BASE_URL_FLAG_OFF:-}"
MODEL_ID="audio-decode-format-test-model"
ENDPOINT="/v1/audio/transcriptions"

if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "ffmpeg is required to generate test fixtures" >&2
    exit 2
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

generate() {
    ffmpeg -hide_banner -loglevel error -y "$@" || {
        echo "failed to generate fixture: ffmpeg $*" >&2
        exit 2
    }
}

# One second of a sine tone, encoded into every format the frontend recognizes.
generate -f lavfi -i "sine=frequency=440:duration=1" -ar 16000 -ac 1 "$tmp/tone.wav"
generate -i "$tmp/tone.wav" -c:a libmp3lame -b:a 64k "$tmp/tone.mp3"
generate -i "$tmp/tone.wav" -c:a flac "$tmp/tone.flac"
generate -i "$tmp/tone.wav" -c:a libopus -b:a 32k -f ogg "$tmp/tone.opus.ogg"
generate -i "$tmp/tone.wav" -c:a libopus -b:a 32k -f webm "$tmp/tone.webm"
generate -i "$tmp/tone.wav" -c:a libvorbis -q:a 4 -f ogg "$tmp/tone.vorbis.ogg"
generate -i "$tmp/tone.wav" -c:a aac -b:a 64k -f mp4 "$tmp/tone.m4a"
generate -i "$tmp/tone.wav" -c:a aac -b:a 64k -f adts "$tmp/tone.aac"
generate -i "$tmp/tone.wav" -c:a pcm_s16be -f aiff "$tmp/tone.aiff"
generate -i "$tmp/tone.wav" -c:a pcm_s16le -f caf "$tmp/tone.caf"
generate -i "$tmp/tone.wav" -c:a libopus -f matroska "$tmp/tone.mka"
if ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libopencore_amrnb; then
    generate -i "$tmp/tone.wav" -c:a libopencore_amrnb -ar 8000 -ac 1 -b:a 12.2k -f amr "$tmp/tone.amr"
else
    # Format detection only needs the AMR magic; keep the check usable without an AMR encoder.
    printf '#!AMR\n' > "$tmp/tone.amr"
fi

# Content that must win over a misleading extension.
cp "$tmp/tone.m4a" "$tmp/disguised.wav"
cp "$tmp/tone.opus.ogg" "$tmp/opus_named.mp3"
cp "$tmp/tone.vorbis.ogg" "$tmp/vorbis_named.wav"
printf 'hello' > "$tmp/garbage.bin"
# Malformed/empty input for a decodable format must be a client error.
cp "$tmp/garbage.bin" "$tmp/garbage.mp3"
: > "$tmp/empty.mp3"

pass_count=0
fail_count=0

pass() {
    pass_count=$((pass_count + 1))
    printf 'ok   %s\n' "$1"
}

fail() {
    fail_count=$((fail_count + 1))
    printf 'FAIL %s\n' "$1"
    if [ -n "${2:-}" ]; then
        printf '     %s\n' "$2"
    fi
}

response_body=""

post_multipart() {
    local base="$1" file="$2"
    response_body="$(curl -sS -o "$tmp/body" -w '%{http_code}' \
        -F "model=$MODEL_ID" -F "file=@$file" \
        "$base$ENDPOINT" 2>>"$tmp/curl.log")" || response_body="000"
    body="$(cat "$tmp/body" 2>/dev/null || true)"
}

post_json_path() {
    local base="$1" file="$2"
    local request
    request="$(printf '{"model":"%s","file":"%s"}' "$MODEL_ID" "$file")"
    response_body="$(curl -sS -o "$tmp/body" -w '%{http_code}' \
        -H 'content-type: application/json' --data-binary "$request" \
        "$base$ENDPOINT" 2>>"$tmp/curl.log")" || response_body="000"
    body="$(cat "$tmp/body" 2>/dev/null || true)"
}

post_json_body() {
    local base="$1" path="$2" request="$3"
    response_body="$(curl -sS -o "$tmp/body" -w '%{http_code}' \
        -H 'content-type: application/json' --data-binary "$request" \
        "$base$path" 2>>"$tmp/curl.log")" || response_body="000"
    body="$(cat "$tmp/body" 2>/dev/null || true)"
}

post_multipart_path() {
    local base="$1" path="$2"
    shift 2
    response_body="$(curl -sS -o "$tmp/body" -w '%{http_code}' \
        "$@" "$base$path" 2>>"$tmp/curl.log")" || response_body="000"
    body="$(cat "$tmp/body" 2>/dev/null || true)"
}

# Supported input must pass the frontend and reach the core, which here reports
# an unknown model id because no such model is loaded.
expect_reaches_core() {
    local label="$1"
    if [ "$response_body" = 000 ]; then
        fail "$label reaches the core" "no response from server"
    elif [[ "$body" != *"unknown model id"* ]]; then
        fail "$label reaches the core" "status=$response_body body=$body"
    else
        pass "$label reaches the core"
    fi
}

# Unsupported input must be rejected by the frontend with HTTP 400, an
# invalid_request_error type and a message naming the detected format.
expect_frontend_reject() {
    local label="$1" format="$2"
    if [ "$response_body" = 400 ] && [[ "$body" == *invalid_request_error* ]] && [[ "$body" == *"$format"* ]]; then
        pass "$label rejected as $format"
    else
        fail "$label rejected as $format" "status=$response_body body=$body"
    fi
}

check_supported() {
    local label="$1" file="$2"
    post_multipart "$BASE_URL" "$file"
    expect_reaches_core "multipart $label"
    post_json_path "$BASE_URL" "$file"
    expect_reaches_core "json $label"
}

check_rejected() {
    local label="$1" file="$2" format="$3"
    post_multipart "$BASE_URL" "$file"
    expect_frontend_reject "multipart $label" "$format"
    post_json_path "$BASE_URL" "$file"
    expect_frontend_reject "json $label" "$format"
}

# Malformed input of a decodable format must be HTTP 400 invalid_request_error,
# never a server error.
expect_client_error() {
    local label="$1"
    if [ "$response_body" = 400 ] && [[ "$body" == *invalid_request_error* ]]; then
        pass "$label returns client error"
    else
        fail "$label returns client error" "status=$response_body body=$body"
    fi
}

# Requests outside the transcription/audio-reference cases must not get the
# frontend's unsupported-format rejection.
expect_not_frontend_reject() {
    local label="$1"
    if [ "$response_body" = 000 ]; then
        fail "$label not rejected by frontend" "no response from server"
    elif [[ "$body" == *"unsupported audio input format"* || "$body" == *"unrecognized audio input format"* ]]; then
        fail "$label not rejected by frontend" "frontend rejected: status=$response_body body=$body"
    else
        pass "$label not rejected by frontend"
    fi
}

echo "strict mode: $BASE_URL"
check_supported "WAV" "$tmp/tone.wav"
check_supported "MP3" "$tmp/tone.mp3"
check_supported "FLAC" "$tmp/tone.flac"
check_supported "Ogg/Opus" "$tmp/tone.opus.ogg"
check_supported "WebM/Opus" "$tmp/tone.webm"

check_rejected "MP4/M4A" "$tmp/tone.m4a" "MP4/M4A/MOV"
check_rejected "ADTS AAC" "$tmp/tone.aac" "AAC"
check_rejected "Ogg/Vorbis" "$tmp/tone.vorbis.ogg" "Ogg/Vorbis"
check_rejected "AIFF" "$tmp/tone.aiff" "AIFF"
check_rejected "CAF" "$tmp/tone.caf" "CAF"
check_rejected "AMR" "$tmp/tone.amr" "AMR"
check_rejected "Matroska" "$tmp/tone.mka" "Matroska"
check_rejected "MP4 bytes in .wav" "$tmp/disguised.wav" "MP4/M4A/MOV"
check_rejected "Vorbis bytes in .wav" "$tmp/vorbis_named.wav" "Ogg/Vorbis"
check_rejected "unrecognized bytes" "$tmp/garbage.bin" "unrecognized"
check_supported "Ogg/Opus bytes in .mp3" "$tmp/opus_named.mp3"

post_multipart "$BASE_URL" "$tmp/garbage.mp3"
expect_client_error "multipart garbage .mp3"
post_json_path "$BASE_URL" "$tmp/garbage.mp3"
expect_client_error "json garbage .mp3"
post_multipart "$BASE_URL" "$tmp/empty.mp3"
expect_client_error "multipart empty .mp3"
post_json_path "$BASE_URL" "$tmp/empty.mp3"
expect_client_error "json empty .mp3"

# Requests that must pass through to the core untouched by the format check.
post_multipart_path "$BASE_URL" "/v1/chat/completions" \
    -F "model=$MODEL_ID" -F "file=@$tmp/tone.m4a"
expect_not_frontend_reject "non-transcription route with MP4"
post_json_body "$BASE_URL" "$ENDPOINT" "$(printf '{"model":"%s"}' "$MODEL_ID")"
expect_reaches_core "json without audio reference"
post_multipart_path "$BASE_URL" "$ENDPOINT" -F "model=$MODEL_ID"
expect_not_frontend_reject "multipart without file part"

if [ -n "$BASE_URL_FLAG_OFF" ]; then
    echo
    echo "default mode (flag off): $BASE_URL_FLAG_OFF"
    for label_file in "MP3:$tmp/tone.mp3" "WAV:$tmp/tone.wav" "FLAC:$tmp/tone.flac" "Ogg/Opus:$tmp/tone.opus.ogg" "WebM/Opus:$tmp/tone.webm"; do
        label="${label_file%%:*}"
        file="${label_file#*:}"
        post_multipart "$BASE_URL_FLAG_OFF" "$file"
        expect_reaches_core "flag off multipart $label"
        post_json_path "$BASE_URL_FLAG_OFF" "$file"
        expect_reaches_core "flag off json $label"
    done

    # Unsupported input passes through to the core instead of getting the
    # frontend format rejection message.
    for label_file in "MP4/M4A:$tmp/tone.m4a" "Ogg/Vorbis:$tmp/tone.vorbis.ogg" "unrecognized:$tmp/garbage.bin"; do
        label="${label_file%%:*}"
        file="${label_file#*:}"
        post_multipart "$BASE_URL_FLAG_OFF" "$file"
        if [ "$response_body" = 000 ]; then
            fail "flag off multipart $label passes through" "no response from server"
        elif [[ "$body" == *"unsupported audio input format"* || "$body" == *"unrecognized audio input format"* ]]; then
            fail "flag off multipart $label passes through" "frontend rejected: status=$response_body body=$body"
        else
            pass "flag off multipart $label passes through"
        fi
        post_json_path "$BASE_URL_FLAG_OFF" "$file"
        if [ "$response_body" = 000 ]; then
            fail "flag off json $label passes through" "no response from server"
        elif [[ "$body" == *"unsupported audio input format"* || "$body" == *"unrecognized audio input format"* ]]; then
            fail "flag off json $label passes through" "frontend rejected: status=$response_body body=$body"
        else
            pass "flag off json $label passes through"
        fi
    done
fi

echo
printf '%d passed, %d failed\n' "$pass_count" "$fail_count"
[ "$fail_count" -eq 0 ]
