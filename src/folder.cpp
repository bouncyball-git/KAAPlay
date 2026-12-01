#include "folder.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <system_error>
#include <vector>

namespace kaa {
namespace {

namespace fs = std::filesystem;

const char* const kExtensions[] = {
    "mkv", "mp4", "m4v", "mov", "avi", "webm", "wmv", "flv", "ts",  "m2ts", "mts", "mpg",  "mpeg", "vob",
    "ogv", "3gp", "mp3", "m4a", "aac", "flac", "wav", "ogg", "opus", "wma", "ac3", "dts", "mka",
};

char Lower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
bool Digit(char c) { return c >= '0' && c <= '9'; }

// Natural order: runs of digits compare as numbers, everything else without case.
bool NaturalLess(const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (Digit(a[i]) && Digit(b[j])) {
            size_t ie = i, je = j;
            while (ie < a.size() && Digit(a[ie])) ++ie;
            while (je < b.size() && Digit(b[je])) ++je;
            // Leading zeros don't count, then the longer number is the larger.
            size_t is = i, js = j;
            while (is + 1 < ie && a[is] == '0') ++is;
            while (js + 1 < je && b[js] == '0') ++js;
            if (ie - is != je - js) return ie - is < je - js;
            const int order = a.compare(is, ie - is, b, js, je - js);
            if (order != 0) return order < 0;
            if (ie - i != je - j) return ie - i > je - j;  // the same number: "01" before "1"
            i = ie;
            j = je;
            continue;
        }
        const char x = Lower(a[i]), y = Lower(b[j]);
        if (x != y) return x < y;
        ++i;
        ++j;
    }
    if (a.size() - i != b.size() - j) return a.size() - i < b.size() - j;
    return a < b;  // same but for case: a fixed order
}

}  // namespace

bool IsMediaFile(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), Lower);
    return std::any_of(std::begin(kExtensions), std::end(kExtensions), [&](const char* e) { return ext == e; });
}

std::string MediaPattern() {
    std::string pattern;
    for (const char* e : kExtensions) {
        if (!pattern.empty()) pattern += ';';
        pattern += std::string("*.") + e;
    }
    return pattern;
}

std::optional<std::string> FolderNeighbour(const std::string& path, int direction) {
    std::error_code ec;
    const fs::path file = fs::u8path(path);
    const fs::path folder = file.parent_path();
    if (folder.empty()) return std::nullopt;
    std::vector<std::string> names;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = it->path().filename().u8string();
        if (IsMediaFile(name)) names.push_back(name);
    }
    if (ec && names.empty()) return std::nullopt;
    const std::string current = file.filename().u8string();
    if (!IsMediaFile(current)) names.push_back(current);  // (opened anyway: it has a place too)
    std::sort(names.begin(), names.end(), NaturalLess);
    names.erase(std::unique(names.begin(), names.end()), names.end());
    const auto at = std::find(names.begin(), names.end(), current);
    if (at == names.end()) return std::nullopt;
    const auto index = static_cast<long long>(at - names.begin()) + (direction < 0 ? -1 : 1);
    if (index < 0 || index >= static_cast<long long>(names.size())) return std::nullopt;
    return (folder / fs::u8path(names[static_cast<size_t>(index)])).u8string();
}

}  // namespace kaa
