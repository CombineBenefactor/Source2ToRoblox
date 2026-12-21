#pragma once
#include "core/Math.h"
#include "source2/KeyValues.h"

#include <map>
#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace s2r {

class GameFileSystem;
class Resource;

// Audio decoded from a .vsnd_c, ready for upload (WAV or MP3 bytes).
struct SoundData {
    std::vector<uint8_t> bytes;
    std::string extension; // "wav" or "mp3"
    double duration = 0;
    int sampleRate = 0;
    int channels = 0;
    bool looped = false;
};

std::optional<SoundData> decodeSound(const Resource& res, double maxSeconds = 420.0, size_t maxBytes = 19 * 1024 * 1024);

// A resolved sound event: what files to play and how.
struct SoundEventInfo {
    std::string name;
    std::string type;
    std::vector<std::string> files; // vsnd paths (all variants)
    double volume = 1.0;
    double pitch = 1.0;
    double radius = 0;          // 0 = 2D / not specified
    double falloffMin = 0, falloffMax = 0;
    bool positional = false;
    std::optional<Vec3> worldPosition; // fixed world position (use_world_position)
    std::vector<std::string> children; // child events (multi-start)
};

class SoundEventDatabase {
public:
    void load(const GameFileSystem& fs);
    bool empty() const { return events_.empty(); }
    size_t size() const { return events_.size(); }
    const KVValue* raw(const std::string& name) const;
    std::vector<std::string> names() const {
        std::vector<std::string> out;
        for (auto& [k, v] : events_) out.push_back(k);
        std::sort(out.begin(), out.end());
        return out;
    }
    // Resolves inheritance ("base") and collects files from nested events.
    std::optional<SoundEventInfo> resolve(const std::string& name) const;

private:
    std::unordered_map<std::string, KVValue> events_; // lowercase name -> definition
};

// One layer of a soundscape.
struct SoundscapeLayer {
    enum class Kind { Event, Looping, Random } kind = Kind::Event;
    std::string event;                 // sound event (Source 2)
    std::vector<std::string> waves;    // direct sound files (Source 1 style / resolved)
    double volume = 1.0;
    double pitch = 1.0;
    int position = -1;                 // index into soundscape entity position targets (-1 = ambient)
    std::optional<Vec3> origin;        // explicit origin
    double timeMin = 0, timeMax = 0;   // random interval (Random)
    double radiusMin = 0, radiusMax = 0;
    bool noChildren = false;           // play only the event's own files (children are separate layers)
};

struct Soundscape {
    std::string name;
    std::vector<SoundscapeLayer> layers;
};

class SoundscapeDatabase {
public:
    void load(const GameFileSystem& fs);
    bool empty() const { return defs_.empty(); }
    size_t size() const { return defs_.size(); }
    // Flattens nested "playsoundscape" entries.
    std::optional<Soundscape> resolve(const std::string& name) const;

private:
    void resolveInto(const std::string& name, double volume, int positionOverride, Soundscape& out, int depth) const;
    std::unordered_map<std::string, KVValue> defs_; // lowercase name -> body
};

} // namespace s2r
