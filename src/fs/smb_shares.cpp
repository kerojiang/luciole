#include "fs/smb_shares.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_set>
#include <utility>

namespace luciole {
  namespace {
    constexpr auto kCacheTtl = std::chrono::milliseconds(500);
    constexpr std::size_t kMaxFileBytes = 64 * 1024;
    constexpr const char* kUsershareDirectory = "/var/lib/samba/usershares";

    std::string_view trimView(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return text;
    }

    std::string trim(std::string_view text) { return std::string(trimView(text)); }

    std::string lowercase(std::string_view text) {
      std::string value(text);
      for (auto& c : value) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      return value;
    }

    std::string normalizeFolder(std::string_view path) {
      if (path.empty()) {
        return {};
      }
      std::string clean = std::filesystem::path(std::string(path)).lexically_normal().generic_string();
      while (clean.size() > 1 && clean.ends_with('/')) {
        clean.pop_back();
      }
      return clean;
    }

    struct Cache {
      std::mutex mutex;
      std::chrono::steady_clock::time_point loadedAt{};
      bool loaded = false;
      std::vector<SmbShare> shares;
      std::unordered_set<std::string> paths;
    };

    Cache& cache() {
      static Cache instance;
      return instance;
    }

    void reloadLocked(Cache& state) {
      state.shares = readSmbSharesFromDirectory(kUsershareDirectory);
      state.paths.clear();
      for (const auto& share : state.shares) {
        if (!share.path.empty()) {
          state.paths.insert(share.path);
        }
      }
      state.loadedAt = std::chrono::steady_clock::now();
      state.loaded = true;
    }

    void ensureFreshLocked(Cache& state) {
      if (!state.loaded || std::chrono::steady_clock::now() - state.loadedAt >= kCacheTtl) {
        reloadLocked(state);
      }
    }
  } // namespace

  SmbShare parseSmbShareFile(std::string_view name, std::string_view contents) {
    SmbShare share;
    share.name = std::string(name);
    std::size_t offset = 0;
    while (offset < contents.size()) {
      const auto end = contents.find('\n', offset);
      const auto line = trim(contents.substr(offset, end == std::string_view::npos ? std::string_view::npos : end - offset));
      offset = end == std::string_view::npos ? contents.size() : end + 1;
      if (line.empty() || line.front() == '#' || line.front() == ';' || line.front() == '[') {
        continue;
      }
      const auto equals = line.find('=');
      if (equals == std::string::npos) {
        continue;
      }
      const std::string key = lowercase(trimView(std::string_view(line).substr(0, equals)));
      const std::string value = trim(std::string_view(line).substr(equals + 1));
      if (key == "path") {
        share.path = normalizeFolder(value);
      } else if (key == "comment") {
        share.comment = value;
      } else if (key == "usershare_acl") {
        share.writable = lowercase(value).find(":f") != std::string::npos;
      } else if (key == "guest_ok") {
        share.guest = lowercase(value) == "y";
      }
    }
    return share;
  }

  std::vector<SmbShare> readSmbSharesFromDirectory(const std::string& directory) {
    std::vector<SmbShare> shares;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
      std::error_code entryEc;
      if (!it->is_regular_file(entryEc)) {
        continue;
      }
      std::ifstream in(it->path(), std::ios::binary);
      if (!in) {
        continue;
      }
      std::string contents(kMaxFileBytes, '\0');
      in.read(contents.data(), static_cast<std::streamsize>(contents.size()));
      const auto read = static_cast<std::size_t>(in.gcount());
      if (read == 0) {
        continue;
      }
      contents.resize(read);
      SmbShare share = parseSmbShareFile(it->path().filename().string(), contents);
      if (share.path.empty()) {
        continue;
      }
      shares.push_back(std::move(share));
    }
    std::ranges::sort(shares, [](const SmbShare& a, const SmbShare& b) { return a.name < b.name; });
    return shares;
  }

  std::vector<SmbShare> smbShares() {
    auto& state = cache();
    const std::scoped_lock lock(state.mutex);
    ensureFreshLocked(state);
    return state.shares;
  }

  void invalidateSmbShares() {
    auto& state = cache();
    const std::scoped_lock lock(state.mutex);
    state.loaded = false;
    state.loadedAt = {};
  }

  std::optional<SmbShare> smbShareForFolder(std::string_view folder) {
    const std::string normalized = normalizeFolder(folder);
    if (normalized.empty()) {
      return std::nullopt;
    }
    auto& state = cache();
    const std::scoped_lock lock(state.mutex);
    ensureFreshLocked(state);
    for (const auto& share : state.shares) {
      if (share.path == normalized) {
        return share;
      }
    }
    return std::nullopt;
  }

  bool smbFolderShared(std::string_view folder) {
    const std::string normalized = normalizeFolder(folder);
    if (normalized.empty()) {
      return false;
    }
    auto& state = cache();
    const std::scoped_lock lock(state.mutex);
    ensureFreshLocked(state);
    return state.paths.contains(normalized);
  }
} // namespace luciole
