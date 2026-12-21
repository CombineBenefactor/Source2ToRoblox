#include "source2/Sound.h"

#include "core/BinaryReader.h"
#include "core/Log.h"
#include "core/Util.h"
#include "source2/FileSystem.h"
#include "source2/Resource.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace s2r {

// ============================================================================
// vsnd decoding
// ============================================================================

namespace {

void put16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(x & 0xFF); v.push_back(x >> 8); }
void put32(std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back((x >> (8 * i)) & 0xFF); }

std::vector<uint8_t> makeWav(const std::vector<int16_t>& samples, int channels, int rate) {
    std::vector<uint8_t> out;
    uint32_t dataSize = static_cast<uint32_t>(samples.size() * 2);
    out.reserve(44 + dataSize);
    out.insert(out.end(), {'R', 'I', 'F', 'F'});
    put32(out, 36 + dataSize);
    out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put32(out, 16);
    put16(out, 1);
    put16(out, static_cast<uint16_t>(channels));
    put32(out, static_cast<uint32_t>(rate));
    put32(out, static_cast<uint32_t>(rate * channels * 2));
    put16(out, static_cast<uint16_t>(channels * 2));
    put16(out, 16);
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    put32(out, dataSize);
    size_t pos = out.size();
    out.resize(pos + dataSize);
    std::memcpy(out.data() + pos, samples.data(), dataSize);
    return out;
}

// Microsoft ADPCM decoder. `header` is the WAVEFORMATEX (+ ADPCM extension) block.
std::vector<int16_t> decodeMsAdpcm(std::span<const uint8_t> data, std::span<const uint8_t> header, int channels) {
    std::vector<int16_t> out;
    if (header.size() < 20) return out;
    uint16_t blockAlign;
    std::memcpy(&blockAlign, header.data() + 12, 2);
    uint16_t samplesPerBlock = 0, numCoef = 0;
    std::vector<std::pair<int, int>> coefs;
    if (header.size() >= 22) {
        std::memcpy(&samplesPerBlock, header.data() + 18, 2);
        std::memcpy(&numCoef, header.data() + 20, 2);
        for (int i = 0; i < numCoef && 22 + i * 4 + 4 <= static_cast<int>(header.size()); ++i) {
            int16_t c1, c2;
            std::memcpy(&c1, header.data() + 22 + i * 4, 2);
            std::memcpy(&c2, header.data() + 24 + i * 4, 2);
            coefs.emplace_back(c1, c2);
        }
    }
    if (coefs.empty()) coefs = {{256, 0}, {512, -256}, {0, 0}, {192, 64}, {240, 0}, {460, -208}, {392, -232}};
    static const int adaptTable[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
    if (channels < 1 || channels > 2 || blockAlign == 0) return out;
    if (samplesPerBlock == 0) samplesPerBlock = static_cast<uint16_t>((blockAlign - 7 * channels) * 2 / channels + 2);

    for (size_t blockStart = 0; blockStart + 7u * channels <= data.size(); blockStart += blockAlign) {
        size_t blockEnd = std::min(data.size(), blockStart + blockAlign);
        const uint8_t* p = data.data() + blockStart;
        int predictor[2] = {0, 0}, delta[2] = {0, 0}, s1[2] = {0, 0}, s2[2] = {0, 0};
        for (int c = 0; c < channels; ++c) predictor[c] = std::min<int>(*p++, static_cast<int>(coefs.size()) - 1);
        for (int c = 0; c < channels; ++c) { int16_t v; std::memcpy(&v, p, 2); delta[c] = v; p += 2; }
        for (int c = 0; c < channels; ++c) { int16_t v; std::memcpy(&v, p, 2); s1[c] = v; p += 2; }
        for (int c = 0; c < channels; ++c) { int16_t v; std::memcpy(&v, p, 2); s2[c] = v; p += 2; }
        for (int c = 0; c < channels; ++c) out.push_back(static_cast<int16_t>(s2[c]));
        for (int c = 0; c < channels; ++c) out.push_back(static_cast<int16_t>(s1[c]));
        int produced = 2;
        int ch = 0;
        while (p < data.data() + blockEnd && produced < samplesPerBlock) {
            uint8_t byte = *p++;
            for (int nib = 0; nib < 2; ++nib) {
                int n = nib == 0 ? (byte >> 4) : (byte & 0x0F);
                int signedN = n >= 8 ? n - 16 : n;
                auto [c1, c2] = coefs[static_cast<size_t>(predictor[ch])];
                int pred = (s1[ch] * c1 + s2[ch] * c2) / 256 + signedN * delta[ch];
                pred = std::clamp(pred, -32768, 32767);
                out.push_back(static_cast<int16_t>(pred));
                s2[ch] = s1[ch];
                s1[ch] = pred;
                delta[ch] = std::max(16, adaptTable[n] * delta[ch] / 256);
                ch = (ch + 1) % channels;
                if (ch == 0) ++produced;
            }
        }
    }
    return out;
}

std::vector<int16_t> pcm8To16(std::span<const uint8_t> data) {
    std::vector<int16_t> out(data.size());
    for (size_t i = 0; i < data.size(); ++i) out[i] = static_cast<int16_t>((static_cast<int>(data[i]) - 128) << 8);
    return out;
}

// Shrinks PCM until it fits the byte budget: downmix to mono, then halve the rate.
void shrinkPcm(std::vector<int16_t>& s, int& channels, int& rate, size_t maxBytes) {
    if (s.size() * 2 + 44 <= maxBytes) return;
    if (channels == 2) {
        std::vector<int16_t> mono(s.size() / 2);
        for (size_t i = 0; i < mono.size(); ++i) mono[i] = static_cast<int16_t>((s[2 * i] + s[2 * i + 1]) / 2);
        s.swap(mono);
        channels = 1;
    }
    while (s.size() * 2 + 44 > maxBytes && rate > 11025) {
        std::vector<int16_t> half(s.size() / 2);
        for (size_t i = 0; i < half.size(); ++i) half[i] = static_cast<int16_t>((s[2 * i] + s[2 * i + 1]) / 2);
        s.swap(half);
        rate /= 2;
    }
    if (s.size() * 2 + 44 > maxBytes) s.resize((maxBytes - 44) / 2);
}

} // namespace

std::optional<SoundData> decodeSound(const Resource& res, double maxSeconds, size_t maxBytes) {
    enum Fmt { PCM16 = 0, PCM8 = 1, MP3 = 2, ADPCM = 3 };
    int format = PCM16, channels = 1, rate = 44100;
    int32_t loopStart = -1;
    uint32_t streamingSize = 0;
    double duration = 0;
    std::vector<uint8_t> header;

    const auto& bytes = res.bytes();
    if (auto* ctrl = res.findBlock(fourcc("CTRL")); ctrl && res.version() >= 5) {
        KVValue c = res.parseBlockKV3(*ctrl);
        const KVValue* s = c.find("m_vSound");
        if (!s) return std::nullopt;
        std::string f = s->getString("m_nFormat");
        format = f == "MP3" ? MP3 : (f == "PCM8" ? PCM8 : PCM16);
        rate = static_cast<int>(s->getInt("m_nRate"));
        channels = static_cast<int>(s->getInt("m_nChannels"));
        loopStart = static_cast<int32_t>(s->getInt("m_nLoopStart", -1));
        duration = s->getDouble("m_flDuration");
        streamingSize = static_cast<uint32_t>(s->getInt("m_nStreamingSize"));
    } else {
        auto* data = res.findBlock(fourcc("DATA"));
        if (!data || data->size == 0) return std::nullopt;
        BinaryReader r(bytes);
        r.seek(data->offset);
        if (res.version() >= 4) {
            rate = r.u16();
            format = r.u8();
            channels = r.u8();
        } else {
            uint32_t info = r.u32();
            auto sub = [&](int off, int n) { return static_cast<int>((info >> off) & ((1u << n) - 1)); };
            int type = sub(0, 2), bits = sub(2, 5), waveFormat = sub(12, 2);
            channels = sub(7, 2);
            rate = sub(14, 16);
            if (type == 2) format = MP3;
            else if (type == 1 && waveFormat == 2) format = ADPCM;
            else if (type == 1 && bits == 8) format = PCM8;
            else format = PCM16;
        }
        loopStart = r.i32();
        r.u32(); // sample count
        duration = r.f32();
        r.u32(); // sentence
        size_t headerPos = r.position();
        uint32_t headerOffset = r.u32();
        int32_t headerSize = r.i32();
        streamingSize = r.u32();
        if (headerSize > 0) {
            BinaryReader hr(bytes);
            hr.seek(headerPos + headerOffset);
            auto h = hr.bytes(static_cast<size_t>(headerSize));
            header.assign(h.begin(), h.end());
        }
    }
    if (streamingSize == 0 || channels <= 0 || rate <= 0) return std::nullopt;
    uint32_t fileSize;
    std::memcpy(&fileSize, bytes.data(), 4);
    if (static_cast<size_t>(fileSize) + streamingSize > bytes.size()) throw ParseError("sound stream truncated");
    std::span<const uint8_t> stream(bytes.data() + fileSize, streamingSize);

    SoundData out;
    out.duration = duration;
    out.looped = loopStart >= 0;
    if (format == MP3) {
        if (duration > maxSeconds || stream.size() > maxBytes) {
            logWarn("Sound skipped: MP3 too long ({:.0f}s)", duration);
            return std::nullopt;
        }
        out.bytes.assign(stream.begin(), stream.end());
        out.extension = "mp3";
        out.sampleRate = rate;
        out.channels = channels;
        return out;
    }
    std::vector<int16_t> pcm;
    if (format == PCM16) {
        pcm.resize(stream.size() / 2);
        std::memcpy(pcm.data(), stream.data(), pcm.size() * 2);
    } else if (format == PCM8) {
        pcm = pcm8To16(stream);
    } else {
        pcm = decodeMsAdpcm(stream, header, channels);
    }
    size_t maxSamples = static_cast<size_t>(maxSeconds * rate) * static_cast<size_t>(channels);
    if (pcm.size() > maxSamples) pcm.resize(maxSamples);
    shrinkPcm(pcm, channels, rate, maxBytes);
    out.bytes = makeWav(pcm, channels, rate);
    out.extension = "wav";
    out.sampleRate = rate;
    out.channels = channels;
    if (out.duration <= 0) out.duration = static_cast<double>(pcm.size()) / channels / rate;
    return out;
}

// ============================================================================
// Sound events
// ============================================================================

void SoundEventDatabase::load(const GameFileSystem& fs) {
    events_.clear();
    auto files = fs.list("soundevents/", ".vsndevts_c");
    for (auto& f : files) {
        auto bytes = fs.read(f);
        if (!bytes) continue;
        try {
            Resource res(std::move(*bytes));
            const KVValue& d = res.data();
            if (!d.isObject()) continue;
            for (auto& [k, v] : d.members()) events_[toLower(k)] = v;
        } catch (const std::exception& e) {
            logDebug("Sound events {}: {}", f, e.what());
        }
    }
    logInfo("Loaded {} sound events from {} files", events_.size(), files.size());
}

const KVValue* SoundEventDatabase::raw(const std::string& name) const {
    auto it = events_.find(toLower(name));
    return it != events_.end() ? &it->second : nullptr;
}

std::optional<SoundEventInfo> SoundEventDatabase::resolve(const std::string& name) const {
    const KVValue* def = raw(name);
    if (!def) return std::nullopt;
    // Flatten inheritance chain: base first, then overrides.
    std::vector<const KVValue*> chain{def};
    for (int depth = 0; depth < 16; ++depth) {
        std::string base = chain.back()->getString("base");
        if (base.empty()) break;
        const KVValue* b = raw(base);
        if (!b || std::find(chain.begin(), chain.end(), b) != chain.end()) break;
        chain.push_back(b);
    }
    auto lookup = [&](std::string_view key) -> const KVValue* {
        for (auto* c : chain)
            if (const KVValue* v = c->find(key)) return v;
        return nullptr;
    };
    SoundEventInfo info;
    info.name = name;
    if (auto* t = lookup("type")) info.type = t->asString();
    if (auto* v = lookup("volume")) info.volume = v->isString() ? parseDouble(v->str()).value_or(1.0) : v->asDouble(1.0);
    if (auto* v = lookup("pitch")) info.pitch = v->isString() ? parseDouble(v->str()).value_or(1.0) : v->asDouble(1.0);
    if (auto* v = lookup("radius")) info.radius = v->asDouble(0);
    if (auto* v = lookup("volume_falloff_min")) info.falloffMin = v->asDouble(0);
    if (auto* v = lookup("volume_falloff_max")) info.falloffMax = v->asDouble(0);
    // Newer games describe falloff with a distance -> volume curve: [[distance, volume, ...], ...].
    if (info.falloffMax <= 0)
        if (auto* curve = lookup("distance_volume_mapping_curve"); curve && curve->size() > 0) {
            double lastX = 0;
            for (size_t i = 0; i < curve->size(); ++i) {
                auto pt = curve->at(i).toNumbers();
                if (pt.size() < 2) continue;
                lastX = pt[0];
                if (pt[1] <= 0.001 && pt[0] > 0) break;
            }
            if (lastX > 0) info.falloffMax = lastX;
        }
    if (auto* uwp = lookup("use_world_position"); uwp && uwp->asInt(0) != 0)
        if (auto* p = lookup("position")) {
            auto v = p->toNumbers();
            if (v.size() >= 3) info.worldPosition = Vec3{v[0], v[1], v[2]};
        }
    std::string type = toLower(info.type);
    info.positional = type.find("3d") != std::string::npos || type.find("point") != std::string::npos ||
                      type.find("fixed_rotation") != std::string::npos || info.radius > 0 || info.falloffMax > 0;

    auto addFiles = [&](const KVValue& v) {
        if (v.isString()) {
            if (!v.str().empty()) info.files.push_back(v.str());
        } else {
            for (auto& s : v.toStrings())
                if (!s.empty()) info.files.push_back(s);
        }
    };
    for (auto* c : chain) {
        if (!info.files.empty()) break;
        for (auto& [k, v] : c->members()) {
            std::string lk = toLower(k);
            if (startsWith(lk, "vsnd_file")) addFiles(v);
        }
    }
    for (auto* c : chain)
        for (auto& [k, v] : c->members()) {
            std::string lk = toLower(k);
            if (!startsWith(lk, "soundevent_") && !startsWith(lk, "random_soundevent_")) continue;
            std::vector<std::string> names = v.isString() ? std::vector<std::string>{v.str()} : v.toStrings();
            for (auto& n : names)
                if (!n.empty() && std::find(info.children.begin(), info.children.end(), n) == info.children.end()) info.children.push_back(n);
        }
    return info;
}

// ============================================================================
// Soundscapes
// ============================================================================

void SoundscapeDatabase::load(const GameFileSystem& fs) {
    defs_.clear();
    std::vector<std::string> files;
    if (auto manifest = fs.readText("scripts/soundscapes_manifest.txt")) {
        KVValue m = parseKV1Text(*manifest);
        auto collect = [&](const KVValue& node, auto&& self) -> void {
            if (!node.isObject()) return;
            for (auto& [k, v] : node.members()) {
                if (v.isString() && (iequals(k, "file") || iequals(k, "precache_file"))) files.push_back(v.str());
                else self(v, self);
            }
        };
        collect(m, collect);
    }
    for (auto& f : fs.list("scripts/", ".txt"))
        if (startsWith(fileNameOf(f), "soundscapes_") && fileNameOf(f) != "soundscapes_manifest.txt" &&
            std::find(files.begin(), files.end(), f) == files.end())
            files.push_back(f);
    for (auto& f : files) {
        auto text = fs.readText(f);
        if (!text) continue;
        try {
            KVValue kv = parseKV1Text(*text);
            for (auto& [k, v] : kv.members())
                if (v.isObject()) defs_[toLower(k)] = v;
        } catch (const std::exception& e) {
            logWarn("Soundscape file {}: {}", f, e.what());
        }
    }
    logInfo("Loaded {} soundscapes", defs_.size());
}

std::optional<Soundscape> SoundscapeDatabase::resolve(const std::string& name) const {
    if (!defs_.contains(toLower(name))) return std::nullopt;
    Soundscape s;
    s.name = name;
    resolveInto(name, 1.0, -1, s, 0);
    return s;
}

namespace {
double parseRangeMid(const KVValue& v, double def, double* lo = nullptr, double* hi = nullptr) {
    auto nums = parseFloatList(v.asString());
    if (nums.empty()) {
        if (lo) *lo = def;
        if (hi) *hi = def;
        return def;
    }
    double a = nums[0], b = nums.size() > 1 ? nums[1] : nums[0];
    if (lo) *lo = std::min(a, b);
    if (hi) *hi = std::max(a, b);
    return (a + b) * 0.5;
}
} // namespace

void SoundscapeDatabase::resolveInto(const std::string& name, double volume, int positionOverride, Soundscape& out, int depth) const {
    if (depth > 8) return;
    auto it = defs_.find(toLower(name));
    if (it == defs_.end()) return;
    for (auto& [key, node] : it->second.members()) {
        std::string k = toLower(key);
        if (!node.isObject()) continue;
        SoundscapeLayer layer;
        layer.volume = parseRangeMid(node["volume"], 1.0) * volume;
        layer.pitch = parseRangeMid(node["pitch"], 100.0) / 100.0;
        if (node.contains("position")) layer.position = static_cast<int>(parseInt(node.getString("position")).value_or(-1));
        if (positionOverride >= 0) layer.position = positionOverride;
        if (node.contains("origin")) {
            auto o = parseFloatList(node.getString("origin"));
            if (o.size() >= 3) layer.origin = Vec3{o[0], o[1], o[2]};
        }
        if (k == "playevent") {
            layer.kind = SoundscapeLayer::Kind::Event;
            layer.event = node.getString("event");
            layer.pitch = 1.0;
            if (node.contains("rand_radius_min")) layer.radiusMin = node.getDouble("rand_radius_min");
            if (node.contains("rand_radius_max")) layer.radiusMax = node.getDouble("rand_radius_max");
            if (!layer.event.empty()) out.layers.push_back(std::move(layer));
        } else if (k == "playlooping") {
            layer.kind = SoundscapeLayer::Kind::Looping;
            std::string wave = node.getString("wave");
            if (!wave.empty()) layer.waves.push_back(wave);
            if (!layer.waves.empty()) out.layers.push_back(std::move(layer));
        } else if (k == "playrandom") {
            layer.kind = SoundscapeLayer::Kind::Random;
            parseRangeMid(node["time"], 10.0, &layer.timeMin, &layer.timeMax);
            const KVValue& rnd = node["rndwave"];
            if (rnd.isObject())
                for (auto& [wk, wv] : rnd.members())
                    if (wv.isString() && !wv.str().empty()) layer.waves.push_back(wv.str());
            if (!layer.waves.empty()) out.layers.push_back(std::move(layer));
        } else if (k == "playsoundscape") {
            std::string child = node.getString("name");
            int pos = node.contains("positionoverride") ? static_cast<int>(parseInt(node.getString("positionoverride")).value_or(-1))
                                                        : positionOverride;
            if (!child.empty() && !iequals(child, name))
                resolveInto(child, parseRangeMid(node["volume"], 1.0) * volume, pos, out, depth + 1);
        }
    }
}

} // namespace s2r
