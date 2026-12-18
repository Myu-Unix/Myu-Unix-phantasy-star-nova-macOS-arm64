// Nova shim replacing Vita3K's util/fs.h: std::filesystem plus the two helpers the shader module uses.
#pragma once
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
namespace fs = std::filesystem;
namespace fs_utils {
inline fs::path utf8_to_path(const std::string &s) { return fs::path(s); }
template <typename T>
bool read_data(const fs::path &p, std::vector<T> &out) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const auto n = static_cast<size_t>(f.tellg());
    out.resize((n + sizeof(T) - 1) / sizeof(T));
    f.seekg(0);
    f.read(reinterpret_cast<char *>(out.data()), n);
    return static_cast<bool>(f);
}
} // namespace fs_utils
