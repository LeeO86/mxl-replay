#pragma once

#include "playout/shotbox.hpp"

#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

struct sqlite3;

namespace replay
{
// A change could not be written (a full or failing disk, a locked file). The API answers 507.
class NotSavedError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// Every function that changes the catalog throws NotSavedError when the change is not stored.
class Catalog
{
public:
    Catalog();
    ~Catalog();
    Catalog(Catalog const&) = delete;
    Catalog& operator=(Catalog const&) = delete;

    void open(std::string const& path);
    void close();

    // Does the changes `work` makes all or none.
    void change(std::function<void()> const& work);

    void upsertClip(ClipRef const& clip);
    void deleteClip(std::string const& id);
    [[nodiscard]] std::vector<ClipRef> clips() const;
    [[nodiscard]] ClipRef clip(std::string const& id) const;

    struct Playlist
    {
        std::string id;
        std::string name;
        std::vector<PlaylistEntry> entries;
        // After its last entry the playlist starts again at its first (SPECIFICATION.md §7).
        bool loop = false;
        // The audio aux track (1.6.0; no source: none).
        AuxTrack aux;
    };
    void upsertPlaylist(Playlist const& playlist);
    void deletePlaylist(std::string const& id);
    [[nodiscard]] std::vector<Playlist> playlists() const;

    // An audio-only library item (1.6.0): 48 kHz stereo float PCM in a file of the library.
    struct AudioItem
    {
        std::string id;
        std::string name;
        // Sample frames (per channel).
        std::int64_t samples = 0;
        std::uint64_t createdNs = 0;
    };
    void upsertAudioItem(AudioItem const& item);
    void deleteAudioItem(std::string const& id);
    [[nodiscard]] std::vector<AudioItem> audioItems() const;
    // Empty id when unknown.
    [[nodiscard]] AudioItem audioItem(std::string const& id) const;

    // Saved setups (1.12.0): JSON documents of the web page by name.
    [[nodiscard]] std::vector<std::string> setups() const;
    // Empty when unknown.
    [[nodiscard]] std::string setup(std::string const& name) const;
    void saveSetup(std::string const& name, std::string const& document);
    // False when unknown.
    bool deleteSetup(std::string const& name);

    void setState(std::string const& key, std::string const& value);
    [[nodiscard]] std::string state(std::string const& key) const;

private:
    sqlite3* db_ = nullptr;
};
} // namespace replay
