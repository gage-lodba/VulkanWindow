#include "PipelineCacheStore.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace vkutil {

namespace {

// Layout of the Vulkan pipeline cache header (spec: "Pipeline Cache Header"):
//   uint32 headerLength
//   uint32 headerVersion
//   uint32 vendorID
//   uint32 deviceID
//   uint8  pipelineCacheUUID[VK_UUID_SIZE]
constexpr size_t kHeaderVersionOffset = sizeof(uint32_t);
constexpr size_t kVendorIDOffset = kHeaderVersionOffset + sizeof(uint32_t);
constexpr size_t kDeviceIDOffset = kVendorIDOffset + sizeof(uint32_t);
constexpr size_t kUUIDOffset = kDeviceIDOffset + sizeof(uint32_t);
constexpr size_t kHeaderSize = kUUIDOffset + VK_UUID_SIZE;
// The spec's VkPipelineCacheHeaderVersionOne is exactly 32 bytes for
// VK_PIPELINE_CACHE_HEADER_VERSION_ONE; keep the parsed offsets in lockstep.
static_assert(kHeaderSize == 32,
              "pipeline cache header version one is 32 bytes");

template <typename T>
auto readScalar(std::span<const std::byte> data, size_t offset) -> T {
  T value{};
  std::memcpy(&value, data.data() + offset, sizeof(T));
  return value;
}

auto currentProcessId() -> int64_t {
#if defined(_WIN32)
  return static_cast<int64_t>(_getpid());
#else
  return static_cast<int64_t>(::getpid());
#endif
}

// Flush a file's contents to disk. Returns false when the flush could not be
// performed, so writeFileAtomically() can avoid publishing a temp file whose
// data may not be durable. On POSIX this is open+fsync; on Windows the CRT
// close only pushes data to the OS cache, so use _commit (FlushFileBuffers) on
// the closed file to make the same "flushed to disk" guarantee. Both paths are
// cheap and only run once per save.
auto syncFile(const fs::path &path) -> bool {
#if defined(_WIN32)
  // _wopen so Windows non-ASCII paths (fs::path::c_str() is wchar_t*) work.
  const int fd = ::_wopen(path.c_str(), _O_WRONLY | _O_BINARY);
  if (fd < 0) return false;
  const bool ok = ::_commit(fd) == 0;
  ::_close(fd);
  return ok;
#else
  const int fd = ::open(path.c_str(), O_WRONLY);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0;
  ::close(fd);
  return ok;
#endif
}

// Make the rename's directory entry durable. POSIX can fsync the parent
// directory; Windows has no portable equivalent (opening a directory handle
// would need FILE_FLAG_BACKUP_SEMANTICS + FlushFileBuffers), so there the
// rename itself relies on the filesystem's metadata journaling. Best-effort
// either way: a failure here is not treated as a failed save.
void syncDirectory(const fs::path &path) {
#if !defined(_WIN32)
  if (int fd = ::open(path.c_str(), O_RDONLY); fd >= 0) {
    ::fsync(fd);
    ::close(fd);
  }
#else
  (void)path;
#endif
}

}  // namespace

auto parsePipelineCacheHeader(std::span<const std::byte> data)
    -> std::optional<PipelineCacheHeader> {
  if (data.size() < kHeaderSize) return std::nullopt;

  PipelineCacheHeader header;
  header.vendorID = readScalar<uint32_t>(data, kVendorIDOffset);
  header.deviceID = readScalar<uint32_t>(data, kDeviceIDOffset);
  std::memcpy(header.pipelineCacheUUID.data(), data.data() + kUUIDOffset,
              VK_UUID_SIZE);
  return header;
}

auto isPipelineCacheAcceptable(std::span<const std::byte> data,
                               const PipelineCacheIdentity &identity) -> bool {
  if (identity.pipelineCacheUUID == nullptr) return false;
  if (data.size() < kHeaderSize) return false;

  // auto: readScalar's explicit template argument already names the type, so
  // spelling it again here is the duplication modernize-use-auto flags.
  const auto headerLength = readScalar<uint32_t>(data, 0);
  const auto headerVersion = readScalar<uint32_t>(data, kHeaderVersionOffset);

  if (headerLength != kHeaderSize) return false;
  if (headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE) return false;

  const auto header = parsePipelineCacheHeader(data);
  if (!header.has_value()) return false;

  if (header->vendorID != identity.vendorID) return false;
  if (header->deviceID != identity.deviceID) return false;
  return std::memcmp(header->pipelineCacheUUID.data(),
                     identity.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

auto defaultCacheDir() -> std::optional<fs::path> {
  // Only an absolute location counts. An empty or relative value would resolve
  // against whatever directory the process happened to be started in — not a
  // per-user cache at all — and the XDG base-directory spec says a relative
  // XDG_CACHE_HOME must be ignored.
  const auto absoluteDir = [](const char *value) -> std::optional<fs::path> {
    if (value == nullptr || value[0] == '\0') return std::nullopt;
    fs::path dir(value);
    if (!dir.is_absolute()) return std::nullopt;
    return dir;
  };

#if defined(_WIN32)
  return absoluteDir(std::getenv("LOCALAPPDATA"));
#elif defined(__APPLE__)
  if (const auto home = absoluteDir(std::getenv("HOME"))) {
    return *home / "Library" / "Caches";
  }
  return std::nullopt;
#else
  if (auto xdg = absoluteDir(std::getenv("XDG_CACHE_HOME"))) {
    return xdg;
  }
  if (const auto home = absoluteDir(std::getenv("HOME"))) {
    return *home / ".cache";
  }
  return std::nullopt;
#endif
}

auto pipelineCachePathIn(const fs::path &dir,
                         const std::string &appName) -> fs::path {
  return dir / appName / "pipeline_cache.bin";
}

auto defaultPipelineCachePath(const std::string &appName)
    -> std::optional<fs::path> {
  if (const auto dir = defaultCacheDir()) {
    return pipelineCachePathIn(*dir, appName);
  }
  // No per-user cache location: report that instead of inventing one. The
  // obvious fallback — the current working directory — is not ours to use: the
  // blob read back from there is handed to the driver, and a directory the
  // user merely happened to start the program in may be shared or writable by
  // others. The caller simply runs without persistence.
  return std::nullopt;
}

void sweepStaleTemps(const fs::path &target, std::chrono::seconds staleAfter) {
  std::error_code ec;
  fs::path dir = target.parent_path();
  if (dir.empty()) {
    // A bare relative target ("cache.bin") keeps its temp files in the
    // current working directory, so sweep there instead of skipping the sweep.
    // current_path() can fail (e.g. deleted CWD); this best-effort sweep then
    // simply does nothing.
    dir = fs::current_path(ec);
    if (ec) return;
  }
  const std::string prefix = target.filename().string() + ".tmp.";

  const auto now = fs::file_time_type::clock::now();

  for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    const std::string filename = it->path().filename().string();
    if (!filename.starts_with(prefix)) continue;  // not one of our temps

    const auto mtime = fs::last_write_time(it->path(), ec);
    if (ec) {
      ec.clear();
      continue;
    }
    if (now - mtime < staleAfter) continue;  // recent — possibly a live writer

    fs::remove(it->path(), ec);
    ec.clear();
  }
}

auto writeFileAtomically(const fs::path &path,
                         std::span<const std::byte> data) -> bool {
  std::error_code ec;
  // Only when there is a parent to create: callers may pass a bare relative
  // filename (e.g. tests, or a caller that derived its own path), whose
  // parent_path() is empty — create_directories("") sets EINVAL. The
  // error_code overload does not throw, so this is not a correctness fix (the
  // file is still written); it just avoids recording a meaningless error in
  // `ec`, which is checked below for the rename. Opening the file fails
  // gracefully and persistence is best-effort.
  if (!path.parent_path().empty()) {
    fs::create_directories(path.parent_path(), ec);
  }

  // PID-suffix the temp name so two concurrent processes don't clobber each
  // other's in-progress writes.
  fs::path tmpPath = path;
  tmpPath += ".tmp." + std::to_string(currentProcessId());

  {
    std::ofstream file(tmpPath, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) return false;
    file.write(reinterpret_cast<const char *>(data.data()),
               static_cast<std::streamsize>(data.size()));
    // Close explicitly and check afterwards: a small blob only reaches the OS
    // when the stream's buffer is flushed by close(), so a full disk or an I/O
    // error can surface there rather than in write(). Letting the destructor
    // close the file would swallow that and publish a truncated cache.
    file.close();
    if (file.fail()) {
      fs::remove(tmpPath, ec);
      return false;
    }
  }

  // Sync data to disk before the rename so a power loss between rename and the
  // kernel flushing dirty pages can't leave a torn cache. A failed flush means
  // durability can't be promised for this blob, so don't publish the temp file.
  if (!syncFile(tmpPath)) {
    fs::remove(tmpPath, ec);
    return false;
  }

  fs::rename(tmpPath, path, ec);
  if (ec) {
    fs::remove(tmpPath, ec);
    return false;
  }

  // fsync the parent directory so the rename itself is durable.
  if (!path.parent_path().empty()) {
    syncDirectory(path.parent_path());
  }
  return true;
}

auto readFileFully(const fs::path &path)
    -> std::optional<std::vector<std::byte>> {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file.is_open()) return std::nullopt;

  const auto size = file.tellg();
  if (size <= 0) return std::nullopt;

  // Explicit pos_type -> size_t/streamsize conversions (a cache file larger
  // than the address space cannot be loaded on a 32-bit host anyway).
  std::vector<std::byte> data(static_cast<size_t>(size));
  file.seekg(0);
  file.read(reinterpret_cast<char *>(data.data()),
            static_cast<std::streamsize>(size));
  if (!file.good()) return std::nullopt;

  return data;
}

PipelineCacheStore::PipelineCacheStore(fs::path cacheFile)
    : cacheFile(std::move(cacheFile)) {}

auto PipelineCacheStore::load(const PipelineCacheIdentity &identity) const
    -> std::optional<std::vector<std::byte>> {
  // Clear out any temp files left by a process killed mid-save.
  sweepStaleTemps(cacheFile);

  auto data = readFileFully(cacheFile);
  if (!data.has_value()) return std::nullopt;

  // A blob built for another device or driver is not valid initial data, and
  // passing it to vkCreatePipelineCache would fail (or be silently ignored).
  if (!isPipelineCacheAcceptable(*data, identity)) return std::nullopt;

  return data;
}

auto PipelineCacheStore::save(std::span<const std::byte> data) const -> bool {
  if (data.empty()) return false;
  return writeFileAtomically(cacheFile, data);
}

}  // namespace vkutil
