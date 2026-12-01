#pragma once

// The media files beside a file, in the order a file manager lists them (natural order:
// "clip2" before "clip10", case ignored), for previous and next clip.

#include <optional>
#include <string>

namespace kaa {

// The media file before (direction -1) or after (+1) `path` in its folder; none at either end,
// or when the folder can't be read. Paths are UTF-8.
std::optional<std::string> FolderNeighbour(const std::string& path, int direction);

// Whether a name has one of the extensions KAAPlay offers in its open dialog.
bool IsMediaFile(const std::string& name);

// The open dialog's pattern: "*.mkv;*.mp4;...".
std::string MediaPattern();

}  // namespace kaa
