#include "frontend.h"
#include "multipart.h"

#include "common.h"

#include "engine/framework/audio/wav_reader.h"
#include "engine/framework/audio/wav_writer.h"
#include "engine/framework/debug/trace.h"
#include "engine/framework/io/json.h"
#include "engine/framework/runtime/errors.h"

#include <nestegg/nestegg.h>
#include <opusfile.h>

#include <algorithm>
#include <cmath>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
#endif
#define MA_NO_DEVICE_IO
#define MA_NO_ENCODING
#define MA_NO_ENGINE
#define MA_NO_GENERATION
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_THREADING
#define MA_NO_WAV
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace minitts::server {
namespace {

using engine::io::json::Value;
using engine::runtime::InvalidRequestError;

constexpr const char * reject_unsupported_env = "AUDIOCPP_AUDIO_DECODE_REJECT_UNSUPPORTED_FORMATS";
constexpr size_t sniff_prefix_bytes = 4096;
constexpr std::string_view whitespace = " \t\r\n";

std::string_view trim(std::string_view text) {
    while (!text.empty() && whitespace.find(text.front()) != std::string_view::npos) {
        text.remove_prefix(1);
    }
    while (!text.empty() && whitespace.find(text.back()) != std::string_view::npos) {
        text.remove_suffix(1);
    }
    return text;
}

bool parse_reject_unsupported_env() {
    const char * raw = std::getenv(reject_unsupported_env);
    if (raw == nullptr) {
        return false;
    }
    const std::string lowered = frontends::lower_ascii(raw);
    const auto value = trim(lowered);
    if (value == "1" || value == "true" || value == "yes" || value == "on") {
        return true;
    }
    if (value.empty() || value == "0" || value == "false" || value == "no" || value == "off") {
        return false;
    }
    throw std::runtime_error(
        std::string(reject_unsupported_env) + ": invalid boolean value '" + raw +
        "'; expected one of 1, true, yes, on, 0, false, no, off");
}

enum class AudioInputFormat {
    Unknown,
    Wav,
    Mp3,
    Flac,
    OggOpus,
    WebmOpus,
    OggVorbis,
    OggOther,
    Matroska,
    Mp4,
    AacAdts,
    Aiff,
    Caff,
    Amr,
};

bool is_decodable(AudioInputFormat format) {
    switch (format) {
        case AudioInputFormat::Mp3:
        case AudioInputFormat::Flac:
        case AudioInputFormat::OggOpus:
        case AudioInputFormat::WebmOpus:
            return true;
        default:
            return false;
    }
}

std::string lower_extension(const std::filesystem::path & path) {
    return frontends::lower_ascii(path.extension().string());
}

AudioInputFormat format_from_extension(std::string_view ext) {
    if (ext == ".wav") {
        return AudioInputFormat::Wav;
    }
    if (ext == ".mp3" || ext == ".mpa" || ext == ".mpeg") {
        return AudioInputFormat::Mp3;
    }
    if (ext == ".flac") {
        return AudioInputFormat::Flac;
    }
    if (ext == ".ogg" || ext == ".opus" || ext == ".oga") {
        return AudioInputFormat::OggOpus;
    }
    if (ext == ".webm" || ext == ".weba") {
        return AudioInputFormat::WebmOpus;
    }
    if (ext == ".m4a" || ext == ".mp4" || ext == ".mov" || ext == ".3gp" || ext == ".3g2") {
        return AudioInputFormat::Mp4;
    }
    if (ext == ".aac") {
        return AudioInputFormat::AacAdts;
    }
    if (ext == ".aiff" || ext == ".aif" || ext == ".aifc") {
        return AudioInputFormat::Aiff;
    }
    if (ext == ".caf") {
        return AudioInputFormat::Caff;
    }
    if (ext == ".amr") {
        return AudioInputFormat::Amr;
    }
    if (ext == ".mkv" || ext == ".mka") {
        return AudioInputFormat::Matroska;
    }
    return AudioInputFormat::Unknown;
}

AudioInputFormat sniff_format(std::string_view data) {
    const auto matches = [&data](size_t offset, std::string_view magic) {
        return data.size() >= offset && data.substr(offset, magic.size()) == magic;
    };
    if ((matches(0, "RIFF") || matches(0, "RF64")) && matches(8, "WAVE")) {
        return AudioInputFormat::Wav;
    }
    if (matches(0, "fLaC")) {
        return AudioInputFormat::Flac;
    }
    if (matches(0, "OggS")) {
        const auto * bytes = reinterpret_cast<const uint8_t *>(data.data());
        if (op_test(nullptr, bytes, data.size()) == 0) {
            return AudioInputFormat::OggOpus;
        }
        if (data.find("vorbis") != std::string_view::npos) {
            return AudioInputFormat::OggVorbis;
        }
        return AudioInputFormat::OggOther;
    }
    if (matches(0, "\x1a\x45\xdf\xa3")) {
        const auto * bytes = reinterpret_cast<const uint8_t *>(data.data());
        if (nestegg_sniff_webm(bytes, data.size()) == 1) {
            return AudioInputFormat::WebmOpus;
        }
        if (nestegg_sniff_mkv(bytes, data.size()) == 1) {
            return AudioInputFormat::Matroska;
        }
        return AudioInputFormat::Unknown;
    }
    if (matches(4, "ftyp")) {
        return AudioInputFormat::Mp4;
    }
    if (data.size() >= 2) {
        const auto b0 = static_cast<uint8_t>(data[0]);
        const auto b1 = static_cast<uint8_t>(data[1]);
        // ADTS AAC shares the 0xFF sync prefix with MPEG audio, so test it first.
        if (b0 == 0xff && (b1 & 0xf6u) == 0xf0u) {
            return AudioInputFormat::AacAdts;
        }
    }
    if (matches(0, "ID3")) {
        return AudioInputFormat::Mp3;
    }
    if (data.size() >= 2) {
        const auto b0 = static_cast<uint8_t>(data[0]);
        const auto b1 = static_cast<uint8_t>(data[1]);
        if (b0 == 0xff && (b1 & 0xe0u) == 0xe0u && (b1 & 0x06u) != 0 && (b1 & 0x18u) != 0x08u) {
            return AudioInputFormat::Mp3;
        }
    }
    if (matches(0, "FORM") && (matches(8, "AIFF") || matches(8, "AIFC"))) {
        return AudioInputFormat::Aiff;
    }
    if (matches(0, "caff")) {
        return AudioInputFormat::Caff;
    }
    if (matches(0, "#!AMR")) {
        return AudioInputFormat::Amr;
    }
    return AudioInputFormat::Unknown;
}

AudioInputFormat sniff_format(const std::vector<uint8_t> & data) {
    if (data.empty()) {
        return AudioInputFormat::Unknown;
    }
    const auto * bytes = reinterpret_cast<const char *>(data.data());
    return sniff_format(std::string_view(bytes, data.size()));
}

ma_encoding_format miniaudio_encoding_format(AudioInputFormat format) {
    switch (format) {
        case AudioInputFormat::Mp3:
            return ma_encoding_format_mp3;
        case AudioInputFormat::Flac:
            return ma_encoding_format_flac;
        default:
            break;
    }
    throw InvalidRequestError("unsupported encoded audio input format");
}

std::string format_name(AudioInputFormat format) {
    switch (format) {
        case AudioInputFormat::Wav:
            return "WAV";
        case AudioInputFormat::Mp3:
            return "MP3";
        case AudioInputFormat::Flac:
            return "FLAC";
        case AudioInputFormat::OggOpus:
            return "Ogg/Opus";
        case AudioInputFormat::WebmOpus:
            return "WebM/Opus";
        case AudioInputFormat::OggVorbis:
            return "Ogg/Vorbis";
        case AudioInputFormat::OggOther:
            return "Ogg";
        case AudioInputFormat::Matroska:
            return "Matroska";
        case AudioInputFormat::Mp4:
            return "MP4/M4A/MOV (AAC)";
        case AudioInputFormat::AacAdts:
            return "AAC (ADTS)";
        case AudioInputFormat::Aiff:
            return "AIFF";
        case AudioInputFormat::Caff:
            return "CAF";
        case AudioInputFormat::Amr:
            return "AMR";
        case AudioInputFormat::Unknown:
            break;
    }
    return "audio";
}

HttpResponse unsupported_format_response(AudioInputFormat format) {
    if (format == AudioInputFormat::Unknown) {
        return error_response(
            400,
            "unrecognized audio input format; supported input formats are WAV, MP3, FLAC, Ogg/Opus and WebM/Opus",
            "invalid_request_error");
    }
    return error_response(
        400,
        "unsupported audio input format: " + format_name(format) +
            "; supported input formats are WAV, MP3, FLAC, Ogg/Opus and WebM/Opus",
        "invalid_request_error");
}

std::vector<uint8_t> read_file_bytes(const std::filesystem::path & path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw InvalidRequestError("could not open encoded audio input: " + path.string());
    }
    input.seekg(0, std::ios::end);
    const auto size = input.tellg();
    if (size < 0) {
        throw InvalidRequestError("failed to size encoded audio input: " + path.string());
    }
    input.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(size));
    if (!data.empty()) {
        input.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!input) {
            throw InvalidRequestError("failed to read encoded audio input: " + path.string());
        }
    }
    return data;
}

std::vector<uint8_t> read_file_prefix(const std::filesystem::path & path, size_t limit) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw InvalidRequestError("could not open audio input: " + path.string());
    }
    std::vector<uint8_t> data(limit);
    input.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(limit));
    if (input.bad()) {
        throw InvalidRequestError("failed to read audio input: " + path.string());
    }
    data.resize(static_cast<size_t>(input.gcount()));
    return data;
}

class MiniaudioDecoder {
public:
    MiniaudioDecoder(std::string_view label, std::string_view data, AudioInputFormat format) {
        auto config = ma_decoder_config_init(ma_format_f32, 0, 0);
        config.encodingFormat = miniaudio_encoding_format(format);
        const auto result = ma_decoder_init_memory(data.data(), data.size(), &config, &decoder_);
        if (result != MA_SUCCESS) {
            throw InvalidRequestError("failed to decode " + format_name(format) + " input: " + std::string(label));
        }
        initialized_ = true;
    }

    MiniaudioDecoder(const MiniaudioDecoder &) = delete;
    MiniaudioDecoder & operator=(const MiniaudioDecoder &) = delete;

    ~MiniaudioDecoder() {
        if (initialized_) {
            ma_decoder_uninit(&decoder_);
        }
    }

    ma_decoder * get() { return &decoder_; }

private:
    ma_decoder decoder_{};
    bool initialized_ = false;
};

engine::audio::WavData decode_ogg_opus(std::string_view label, std::string_view data) {
    const auto * bytes = reinterpret_cast<const unsigned char *>(data.data());
    std::unique_ptr<OggOpusFile, decltype(&op_free)> file(
        op_open_memory(bytes, data.size(), nullptr), op_free);
    if (!file) {
        throw engine::runtime::InvalidRequestError("Invalid or unsupported Ogg/Opus input: " + std::string(label));
    }

    // Opus always decodes at 48 kHz. A single WAV cannot change channel count between links.
    const int channels = op_channel_count(file.get(), 0);
    for (int i = 1; i < op_link_count(file.get()); ++i) {
        if (op_channel_count(file.get(), i) != channels) {
            throw engine::runtime::InvalidRequestError("Ogg/Opus input changes channel count: " + std::string(label));
        }
    }

    engine::audio::WavData audio{48000, channels, {}};
    std::vector<float> buffer(5760 * channels);  // Maximum 120 ms Opus packet.
    for (;;) {
        const int frames = op_read_float(file.get(), buffer.data(), static_cast<int>(buffer.size()), nullptr);
        if (frames == 0) break;
        if (frames < 0) {
            throw engine::runtime::InvalidRequestError("Failed to decode Ogg/Opus input: " + std::string(label));
        }
        audio.samples.insert(audio.samples.end(), buffer.begin(), buffer.begin() + frames * channels);
    }
    if (audio.samples.empty()) {
        throw engine::runtime::InvalidRequestError("Empty Ogg/Opus input: " + std::string(label));
    }
    return audio;
}

engine::audio::WavData decode_webm_opus(std::string_view label, std::string_view data) {
    using engine::runtime::InvalidRequestError;
    struct Input {
        std::string_view bytes;
        int64_t position = 0;
    } input{data};
    nestegg_io io{
        [](void * dst, size_t length, void * user) -> int64_t {
            auto & in = *static_cast<Input *>(user);
            const auto count = in.bytes.copy(static_cast<char *>(dst), length, static_cast<size_t>(in.position));
            in.position += static_cast<int64_t>(count);
            return static_cast<int64_t>(count);
        },
        [](int64_t offset, int origin, void * user) {
            auto & in = *static_cast<Input *>(user);
            const auto size = static_cast<int64_t>(in.bytes.size());
            const auto base = origin == NESTEGG_SEEK_END ? size : origin == NESTEGG_SEEK_CUR ? in.position : 0;
            if (offset < -base || offset > size - base) return -1;
            in.position = base + offset;
            return 0;
        },
        [](void * user) { return static_cast<Input *>(user)->position; },
        &input,
    };

    nestegg * raw = nullptr;
    if (nestegg_init(&raw, io, nullptr, -1) != 0) {
        throw InvalidRequestError("Invalid WebM input: " + std::string(label));
    }
    std::unique_ptr<nestegg, decltype(&nestegg_destroy)> file(raw, nestegg_destroy);
    unsigned tracks = 0;
    nestegg_track_count(file.get(), &tracks);
    unsigned track = 0;
    while (track < tracks && nestegg_track_codec_id(file.get(), track) != NESTEGG_CODEC_OPUS) ++track;
    if (track == tracks) throw InvalidRequestError("No Opus track in WebM input: " + std::string(label));

    unsigned char * header = nullptr;
    size_t length = 0;
    OpusHead head{};
    if (nestegg_track_codec_data(file.get(), track, 0, &header, &length) != 0 ||
        opus_head_parse(&head, header, length) != 0) {
        throw InvalidRequestError("Invalid WebM Opus header: " + std::string(label));
    }
    const int channels = head.channel_count;
    int error = 0;
    std::unique_ptr<OpusMSDecoder, decltype(&opus_multistream_decoder_destroy)> decoder(
        opus_multistream_decoder_create(48000, channels, head.stream_count, head.coupled_count, head.mapping, &error),
        opus_multistream_decoder_destroy);
    if (!decoder || opus_multistream_decoder_ctl(decoder.get(), OPUS_SET_GAIN(head.output_gain)) != OPUS_OK) {
        throw std::runtime_error("Failed to initialize WebM Opus decoder");
    }

    engine::audio::WavData audio{48000, channels, {}};
    std::vector<float> buffer(5760 * channels);
    // CodecDelay represents the same leading samples as OpusHead pre-skip.
    int skip = head.pre_skip;
    for (;;) {
        nestegg_packet * next = nullptr;
        const int status = nestegg_read_packet(file.get(), &next);
        if (status == 0) break;
        if (status < 0) throw InvalidRequestError("Invalid WebM packet: " + std::string(label));
        std::unique_ptr<nestegg_packet, decltype(&nestegg_free_packet)> packet(next, nestegg_free_packet);
        unsigned index = 0;
        nestegg_packet_track(packet.get(), &index);
        if (index != track) continue;

        const auto start = audio.samples.size();
        unsigned count = 0;
        nestegg_packet_count(packet.get(), &count);
        for (unsigned i = 0; i < count; ++i) {
            unsigned char * bytes = nullptr;
            size_t size = 0;
            if (nestegg_packet_data(packet.get(), i, &bytes, &size) != 0 || size == 0 || size > INT32_MAX) {
                throw InvalidRequestError("Invalid WebM Opus frame: " + std::string(label));
            }
            const int frames = opus_multistream_decode_float(decoder.get(), bytes, static_cast<opus_int32>(size),
                                                             buffer.data(), 5760, 0);
            if (frames < 0) throw InvalidRequestError("Failed to decode WebM Opus frame: " + std::string(label));
            const int drop = std::min(skip, frames);
            skip -= drop;
            audio.samples.insert(audio.samples.end(), buffer.begin() + drop * channels, buffer.begin() + frames * channels);
        }
        // DiscardPadding is signed nanoseconds for the entire block, including laced frames.
        int64_t padding = 0;
        if (nestegg_packet_discard_padding(packet.get(), &padding) == 0 && padding != 0) {
            const auto trim = static_cast<size_t>(std::abs(static_cast<double>(padding)) * 48000 / 1e9 + 0.5);
            if (trim > (audio.samples.size() - start) / channels) {
                throw InvalidRequestError("Invalid WebM discard padding: " + std::string(label));
            }
            if (padding > 0) audio.samples.resize(audio.samples.size() - trim * channels);
            else audio.samples.erase(audio.samples.begin() + start, audio.samples.begin() + start + trim * channels);
        }
    }
    if (audio.samples.empty()) throw InvalidRequestError("Empty WebM Opus input: " + std::string(label));
    return audio;
}

engine::audio::WavData decode_encoded_audio(
    std::string_view label,
    std::string_view data,
    AudioInputFormat format) {
    if (format == AudioInputFormat::WebmOpus) return decode_webm_opus(label, data);
    if (format == AudioInputFormat::OggOpus) {
        return decode_ogg_opus(label, data);
    }
    if (data.empty()) {
        throw InvalidRequestError("empty " + format_name(format) + " input: " + std::string(label));
    }

    MiniaudioDecoder decoder(label, data, format);

    ma_format sample_format{};
    ma_uint32 channels = 0;
    ma_uint32 sample_rate = 0;
    if (ma_decoder_get_data_format(decoder.get(), &sample_format, &channels, &sample_rate, nullptr, 0) != MA_SUCCESS) {
        throw InvalidRequestError("failed to read " + format_name(format) + " input format: " + std::string(label));
    }
    if (sample_format != ma_format_f32 || channels == 0 || sample_rate == 0) {
        throw InvalidRequestError("invalid decoded " + format_name(format) + " input format: " + std::string(label));
    }

    std::vector<float> samples;
    std::vector<float> frames(4096u * channels);
    for (;;) {
        ma_uint64 frames_read = 0;
        const auto result = ma_decoder_read_pcm_frames(decoder.get(), frames.data(), 4096, &frames_read);
        if (frames_read > 0) {
            samples.insert(
                samples.end(),
                frames.begin(),
                frames.begin() + static_cast<std::ptrdiff_t>(frames_read * channels));
        }
        if (result == MA_AT_END) {
            break;
        }
        if (result != MA_SUCCESS) {
            throw InvalidRequestError("failed while decoding " + format_name(format) + " input: " + std::string(label));
        }
        if (frames_read == 0) {
            break;
        }
    }
    if (samples.empty()) {
        throw InvalidRequestError("decoded " + format_name(format) + " input is empty: " + std::string(label));
    }

    engine::audio::WavData audio;
    audio.sample_rate = static_cast<int>(sample_rate);
    audio.channels = static_cast<int>(channels);
    audio.samples = std::move(samples);
    return audio;
}

engine::audio::WavData decode_encoded_audio(
    std::string_view label,
    const std::vector<uint8_t> & data,
    AudioInputFormat format) {
    const auto * bytes = reinterpret_cast<const char *>(data.data());
    return decode_encoded_audio(label, std::string_view(bytes, data.size()), format);
}

std::filesystem::path write_temp_wav(
    ServerFrontendContext & context,
    std::string_view filename,
    const engine::audio::WavData & audio) {
    std::string wav_name = std::filesystem::path(std::string(filename)).stem().string();
    if (wav_name.empty()) {
        wav_name = "audio";
    }
    wav_name += ".wav";
    const auto path = context.make_frontend_temp_path(wav_name);
    engine::audio::write_pcm16_wav(path, audio.sample_rate, audio.channels, audio.samples);
    return path;
}

struct PathConversion {
    std::optional<std::filesystem::path> wav_path;
    bool reject = false;
    AudioInputFormat rejected_format = AudioInputFormat::Unknown;
};

PathConversion convert_path_if_encoded_audio(
    ServerFrontendContext & context,
    const std::filesystem::path & request_path,
    bool reject_unsupported) {
    const auto path = context.resolve_request_path(request_path);
    const auto prefix = read_file_prefix(path, sniff_prefix_bytes);
    auto format = sniff_format(prefix);
    if (format == AudioInputFormat::Unknown) {
        format = format_from_extension(lower_extension(path));
    }
    if (format == AudioInputFormat::Wav) {
        return {};
    }
    if (!is_decodable(format)) {
        if (!reject_unsupported) {
            return {};
        }
        return {std::nullopt, true, format};
    }
    const auto bytes = read_file_bytes(path);
    const auto decoded = decode_encoded_audio(path.string(), bytes, format);
    return {write_temp_wav(context, path.filename().string(), decoded), false, AudioInputFormat::Unknown};
}

AudioInputFormat upload_format(const MultipartPart & part) {
    const auto format = sniff_format(part.data);
    if (format != AudioInputFormat::Unknown) {
        return format;
    }
    return format_from_extension(lower_extension(part.filename));
}

bool rewrite_json_transcription(
    ServerFrontendContext & context,
    ServerFrontendRequest & request,
    bool reject_unsupported) {
    if (!frontends::is_json_request(request.request)) {
        return false;
    }

    const auto body = engine::io::json::parse(request.request.body);
    if (!body.is_object()) {
        return false;
    }

    Value::Object fields = body.as_object();
    const char * audio_key = nullptr;
    for (const char * key : {"audio", "audio_path", "file"}) {
        const auto it = fields.find(key);
        if (it != fields.end()) {
            if (!it->second.is_string()) {
                return false;
            }
            audio_key = key;
            break;
        }
    }
    if (audio_key == nullptr) {
        return false;
    }

    const auto converted = convert_path_if_encoded_audio(
        context, fields.at(audio_key).as_string(), reject_unsupported);
    if (converted.reject) {
        request.response = unsupported_format_response(converted.rejected_format);
        return true;
    }
    if (!converted.wav_path.has_value()) {
        return false;
    }

    fields[audio_key] = Value::make_string(converted.wav_path->string());
    request.request = frontends::json_forward_request(request.request, std::move(fields));
    return true;
}

bool rewrite_multipart_transcription(
    ServerFrontendContext & context,
    ServerFrontendRequest & request,
    bool reject_unsupported) {
    std::string content_type;
    if (const auto it = request.request.headers.find("content-type"); it != request.request.headers.end()) {
        content_type = it->second;
    }
    if (engine::debug::log_enabled()) {
        engine::debug::log_message(
            "[MP3_FRONTEND_DEBUG] audio_decode.multipart.enter content_type=" + content_type +
            " body_bytes=" + std::to_string(request.request.body.size()));
    }
    const auto boundary = extract_multipart_boundary(content_type);
    if (!boundary.has_value()) {
        if (engine::debug::log_enabled()) {
            engine::debug::log_message("[MP3_FRONTEND_DEBUG] audio_decode.multipart.no_boundary");
        }
        return false;
    }

    const auto parts = parse_multipart_body(request.request.body, *boundary);
    if (engine::debug::log_enabled()) {
        engine::debug::log_message(
            "[MP3_FRONTEND_DEBUG] audio_decode.multipart.parts count=" + std::to_string(parts.size()) +
            " boundary_bytes=" + std::to_string(boundary->size()));
    }
    const MultipartPart * file_part = nullptr;
    Value::Object fields;
    for (const auto & part : parts) {
        if (engine::debug::log_enabled()) {
            engine::debug::log_message(
                "[MP3_FRONTEND_DEBUG] audio_decode.multipart.part name=" + part.name +
                " filename=" + (part.filename.empty() ? std::string("<none>") : part.filename) +
                " bytes=" + std::to_string(part.data.size()));
        }
        if (part.name == "file") {
            file_part = &part;
        } else if (part.name == "model") {
            fields["model"] = Value::make_string(part.data);
        } else if (part.name == "language") {
            fields["language"] = Value::make_string(part.data);
        } else if (part.name == "prompt" || part.name == "text") {
            fields["text"] = Value::make_string(part.data);
        } else if (part.name == "busy_timeout_ms") {
            try {
                fields["busy_timeout_ms"] = Value::make_number(std::stoi(part.data));
            } catch (const std::exception &) {
                throw std::runtime_error("multipart busy_timeout_ms field must be an integer");
            }
        } else if (part.name == "stream") {
            if (part.data == "true" || part.data == "True" || part.data == "1") {
                fields["stream"] = Value::make_bool(true);
            } else if (part.data == "false" || part.data == "False" || part.data == "0") {
                fields["stream"] = Value::make_bool(false);
            } else {
                throw std::runtime_error("multipart transcription stream field must be true or false");
            }
        }
    }
    if (file_part == nullptr) {
        if (engine::debug::log_enabled()) {
            engine::debug::log_message("[MP3_FRONTEND_DEBUG] audio_decode.multipart.no_file_part");
        }
        return false;
    }

    const auto format = upload_format(*file_part);
    if (format == AudioInputFormat::Wav) {
        return false;
    }
    if (!is_decodable(format)) {
        if (engine::debug::log_enabled()) {
            engine::debug::log_message(
                "[MP3_FRONTEND_DEBUG] audio_decode.multipart.unsupported_format format=" + format_name(format) +
                " filename=" + (file_part->filename.empty() ? std::string("<none>") : file_part->filename) +
                " bytes=" + std::to_string(file_part->data.size()));
        }
        if (reject_unsupported) {
            request.response = unsupported_format_response(format);
            return true;
        }
        return false;
    }
    if (engine::debug::log_enabled()) {
        engine::debug::log_message(
            "[MP3_FRONTEND_DEBUG] audio_decode.multipart.format " + format_name(format));
    }
    const auto model = fields.find("model");
    if (model == fields.end() || !model->second.is_string() || model->second.as_string().empty()) {
        throw std::runtime_error("multipart transcription request requires a 'model' field");
    }
    if (file_part->data.empty()) {
        throw InvalidRequestError("multipart transcription request requires a non-empty 'file' field");
    }

    const auto decoded = decode_encoded_audio(
        file_part->filename.empty() ? std::string_view("multipart upload") : std::string_view(file_part->filename),
        file_part->data,
        format);
    if (engine::debug::log_enabled()) {
        engine::debug::log_message(
            "[MP3_FRONTEND_DEBUG] audio_decode.decoded sample_rate=" + std::to_string(decoded.sample_rate) +
            " channels=" + std::to_string(decoded.channels) +
            " samples=" + std::to_string(decoded.samples.size()));
    }
    const auto wav_path = write_temp_wav(context, file_part->filename, decoded);
    if (engine::debug::log_enabled()) {
        engine::debug::log_message("[MP3_FRONTEND_DEBUG] audio_decode.temp_wav " + wav_path.string());
    }
    fields["file"] = Value::make_string(wav_path.string());

    request.request = frontends::json_forward_request(request.request, std::move(fields));
    if (engine::debug::log_enabled()) {
        engine::debug::log_message(
            "[MP3_FRONTEND_DEBUG] audio_decode.forward_json body_bytes=" +
            std::to_string(request.request.body.size()));
    }
    return true;
}

class AudioDecodeModule final : public ServerFrontendModule {
public:
    AudioDecodeModule() : reject_unsupported_(parse_reject_unsupported_env()) {}

    std::string_view name() const override { return "audio_decode"; }

    std::optional<FrontendPreContract> pre_contract() const override {
        return FrontendPreContract{
            "POST",
            "/v1/audio/transcriptions",
            frontend_contracts::client_encoded_audio_request,
            frontend_contracts::core_wav_audio_request,
        };
    }

    void pre_process(ServerFrontendContext & context, ServerFrontendRequest & request) override {
        if (request.request.method != "POST" || request.request.path != "/v1/audio/transcriptions") {
            return;
        }
        if (rewrite_json_transcription(context, request, reject_unsupported_)) {
            return;
        }
        (void) rewrite_multipart_transcription(context, request, reject_unsupported_);
    }

private:
    bool reject_unsupported_ = false;
};

std::unique_ptr<ServerFrontendModule> make_audio_decode_module() {
    return std::make_unique<AudioDecodeModule>();
}

} // namespace

void register_audio_decode_module(ServerFrontendRegistry & registry) {
    registry.add(make_audio_decode_module);
}

} // namespace minitts::server
