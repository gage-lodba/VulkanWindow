#include <doctest/doctest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "PipelineCacheStore.h"

#if !defined(_WIN32)
#include <sys/resource.h>

#include <csignal>
#endif

// The pipeline-cache persistence logic lives in PipelineCacheStore precisely so
// it can be tested here: none of these cases needs a Vulkan instance, a
// device, a window, or a display. Before the split this logic was unreachable
// from the test binary — it was buried in VulkanContext::createPipelineCache /
// savePipelineCache, which cannot be constructed in a unit test.

namespace {

namespace fs = std::filesystem;

constexpr size_t kHeaderVersionOffset = sizeof(uint32_t);
constexpr size_t kVendorIDOffset = kHeaderVersionOffset + sizeof(uint32_t);
constexpr size_t kDeviceIDOffset = kVendorIDOffset + sizeof(uint32_t);
constexpr size_t kUUIDOffset = kDeviceIDOffset + sizeof(uint32_t);
constexpr size_t kHeaderSize = kUUIDOffset + VK_UUID_SIZE;

void writeScalarAt(std::vector<std::byte> &data, size_t offset,
                   uint32_t value) {
  std::memcpy(data.data() + offset, &value, sizeof(value));
}

constexpr uint32_t kTestVendor = 0x10DE;
constexpr uint32_t kTestDevice = 0x2684;

// A well-formed cache blob: correct header, then arbitrary payload bytes.
auto makeValidCacheBlob(uint8_t uuidSeed = 0xAB) -> std::vector<std::byte> {
  std::vector<std::byte> data(kHeaderSize + 16, std::byte{0x42});
  writeScalarAt(data, 0, static_cast<uint32_t>(kHeaderSize));
  writeScalarAt(data, kHeaderVersionOffset,
                VK_PIPELINE_CACHE_HEADER_VERSION_ONE);
  writeScalarAt(data, kVendorIDOffset, kTestVendor);
  writeScalarAt(data, kDeviceIDOffset, kTestDevice);
  for (size_t i = 0; i < VK_UUID_SIZE; ++i) {
    data[kUUIDOffset + i] = static_cast<std::byte>(uuidSeed + i);
  }
  return data;
}

auto testUuid(uint8_t seed = 0xAB) -> std::vector<std::byte> {
  std::vector<std::byte> uuid(VK_UUID_SIZE);
  for (size_t i = 0; i < VK_UUID_SIZE; ++i) {
    uuid[i] = static_cast<std::byte>(seed + i);
  }
  return uuid;
}

// Owns a unique scratch directory removed on destruction, so cases can't leak
// files into the repo or into each other.
class TempDir {
 public:
  TempDir() {
    path_ = fs::temp_directory_path() /
            ("VulkanWindowCacheTest-" +
             std::to_string(static_cast<uint64_t>(
                 std::chrono::steady_clock::now().time_since_epoch().count())) +
             "-" + std::to_string(counter_++));
    fs::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  TempDir(const TempDir &) = delete;
  auto operator=(const TempDir &) -> TempDir & = delete;
  TempDir(TempDir &&) = delete;
  auto operator=(TempDir &&) -> TempDir & = delete;

  [[nodiscard]] auto path() const -> const fs::path & { return path_; }

 private:
  fs::path path_;
  static inline uint64_t counter_{0};
};

auto identityFor(const std::vector<std::byte> &uuid)
    -> vkutil::PipelineCacheIdentity {
  return vkutil::PipelineCacheIdentity{
      kTestVendor, kTestDevice, reinterpret_cast<const uint8_t *>(uuid.data())};
}

}  // namespace

// ---- environment manipulation helpers --------------------------------------
//
// The platform cache-directory tests have to control the environment, and those
// variables are process-global, so every change is scoped and restored.

namespace {

#if defined(_WIN32)
auto getEnvVar(const char *name) -> std::optional<std::string> {
  char *buffer = nullptr;
  size_t size = 0;
  if (_dupenv_s(&buffer, &size, name) != 0 || buffer == nullptr) {
    return std::nullopt;
  }
  std::string value(buffer);
  std::free(buffer);
  return value;
}
auto setEnvVar(const char *name, const char *value) -> bool {
  return _putenv_s(name, value == nullptr ? "" : value) == 0;
}
#else
auto getEnvVar(const char *name) -> std::optional<std::string> {
  if (const char *value = std::getenv(name)) return std::string(value);
  return std::nullopt;
}
auto setEnvVar(const char *name, const char *value) -> bool {
  if (value == nullptr) return unsetenv(name) == 0;
  return setenv(name, value, 1) == 0;
}
#endif

/// Set (or, with std::nullopt, unset) `name` until destruction, then restore
/// whatever value it had before.
class ScopedEnvVar {
 public:
  ScopedEnvVar(const char *name, std::optional<std::string> value)
      : name_(name) {
    previous_ = getEnvVar(name);
    setEnvVar(name, value.has_value() ? value->c_str() : nullptr);
  }
  ~ScopedEnvVar() {
    setEnvVar(name_.c_str(),
              previous_.has_value() ? previous_->c_str() : nullptr);
  }
  ScopedEnvVar(const ScopedEnvVar &) = delete;
  auto operator=(const ScopedEnvVar &) -> ScopedEnvVar & = delete;
  ScopedEnvVar(ScopedEnvVar &&) = delete;
  auto operator=(ScopedEnvVar &&) -> ScopedEnvVar & = delete;

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

/// chdir() into a directory for the lifetime of the object.
class ScopedCurrentPath {
 public:
  explicit ScopedCurrentPath(const fs::path &path)
      : previous_(fs::current_path()) {
    fs::current_path(path);
  }
  ~ScopedCurrentPath() { fs::current_path(previous_); }
  ScopedCurrentPath(const ScopedCurrentPath &) = delete;
  auto operator=(const ScopedCurrentPath &) -> ScopedCurrentPath & = delete;
  ScopedCurrentPath(ScopedCurrentPath &&) = delete;
  auto operator=(ScopedCurrentPath &&) -> ScopedCurrentPath & = delete;

 private:
  fs::path previous_;
};

#if !defined(_WIN32)
/// Caps the size of any file this process may write, for the lifetime of the
/// object — the only portable way to make a file write fail on demand without
/// a full disk. Exceeding the limit normally raises SIGXFSZ, whose default
/// action kills the process, so the signal is ignored while the limit is in
/// force and the write fails with EFBIG instead.
class ScopedFileSizeLimit {
 public:
  explicit ScopedFileSizeLimit(rlim_t bytes)
      : previousHandler_(std::signal(SIGXFSZ, SIG_IGN)) {
    if (getrlimit(RLIMIT_FSIZE, &previous_) != 0) return;
    rlimit limited = previous_;
    limited.rlim_cur = bytes;
    active_ = setrlimit(RLIMIT_FSIZE, &limited) == 0;
  }
  ~ScopedFileSizeLimit() {
    if (active_) setrlimit(RLIMIT_FSIZE, &previous_);
    std::signal(SIGXFSZ, previousHandler_);
  }
  ScopedFileSizeLimit(const ScopedFileSizeLimit &) = delete;
  auto operator=(const ScopedFileSizeLimit &) -> ScopedFileSizeLimit & = delete;
  ScopedFileSizeLimit(ScopedFileSizeLimit &&) = delete;
  auto operator=(ScopedFileSizeLimit &&) -> ScopedFileSizeLimit & = delete;

  /// False when the limit could not be installed; the caller should skip.
  [[nodiscard]] auto active() const -> bool { return active_; }

 private:
  void (*previousHandler_)(int);
  rlimit previous_{};
  bool active_{false};
};
#endif

}  // namespace

// ---- parsePipelineCacheHeader ----------------------------------------------

TEST_CASE("parsePipelineCacheHeader rejects data shorter than a header") {
  const std::vector<std::byte> empty;
  CHECK_FALSE(vkutil::parsePipelineCacheHeader(empty).has_value());

  const std::vector<std::byte> partial(kHeaderSize - 1, std::byte{0});
  CHECK_FALSE(vkutil::parsePipelineCacheHeader(partial).has_value());
}

TEST_CASE("parsePipelineCacheHeader extracts vendor, device and UUID") {
  const auto blob = makeValidCacheBlob(0x11);
  const auto header = vkutil::parsePipelineCacheHeader(blob);

  REQUIRE(header.has_value());
  CHECK(header->vendorID == kTestVendor);
  CHECK(header->deviceID == kTestDevice);
  for (size_t i = 0; i < VK_UUID_SIZE; ++i) {
    CHECK(header->pipelineCacheUUID[i] == static_cast<uint8_t>(0x11 + i));
  }
}

// ---- isPipelineCacheAcceptable ---------------------------------------------

TEST_CASE("isPipelineCacheAcceptable accepts a matching blob") {
  const auto blob = makeValidCacheBlob();
  const auto uuid = testUuid();
  CHECK(vkutil::isPipelineCacheAcceptable(blob, identityFor(uuid)));
}

TEST_CASE("isPipelineCacheAcceptable rejects a truncated blob") {
  const auto uuid = testUuid();
  std::vector<std::byte> truncated(kHeaderSize - 1, std::byte{0});
  CHECK_FALSE(vkutil::isPipelineCacheAcceptable(truncated, identityFor(uuid)));
}

TEST_CASE("isPipelineCacheAcceptable rejects a wrong vendor or device") {
  const auto uuid = testUuid();

  SUBCASE("vendor mismatch") {
    auto blob = makeValidCacheBlob();
    writeScalarAt(blob, kVendorIDOffset, kTestVendor + 1);
    CHECK_FALSE(vkutil::isPipelineCacheAcceptable(blob, identityFor(uuid)));
  }

  SUBCASE("device mismatch") {
    auto blob = makeValidCacheBlob();
    writeScalarAt(blob, kDeviceIDOffset, kTestDevice + 1);
    CHECK_FALSE(vkutil::isPipelineCacheAcceptable(blob, identityFor(uuid)));
  }
}

TEST_CASE("isPipelineCacheAcceptable rejects a UUID from another device") {
  const auto blob = makeValidCacheBlob(0xAB);
  const auto otherUuid = testUuid(0x01);  // same vendor/device, new driver UUID
  CHECK_FALSE(vkutil::isPipelineCacheAcceptable(blob, identityFor(otherUuid)));
}

TEST_CASE("isPipelineCacheAcceptable rejects a bad header length or version") {
  const auto uuid = testUuid();

  SUBCASE("headerLength not equal to the spec header size") {
    auto blob = makeValidCacheBlob();
    writeScalarAt(blob, 0, static_cast<uint32_t>(kHeaderSize) + 4);
    CHECK_FALSE(vkutil::isPipelineCacheAcceptable(blob, identityFor(uuid)));
  }

  SUBCASE("headerVersion not VK_PIPELINE_CACHE_HEADER_VERSION_ONE") {
    auto blob = makeValidCacheBlob();
    writeScalarAt(blob, kHeaderVersionOffset,
                  VK_PIPELINE_CACHE_HEADER_VERSION_ONE + 1);
    CHECK_FALSE(vkutil::isPipelineCacheAcceptable(blob, identityFor(uuid)));
  }
}

TEST_CASE("isPipelineCacheAcceptable rejects a null UUID pointer") {
  const auto blob = makeValidCacheBlob();
  const vkutil::PipelineCacheIdentity noUuid{kTestVendor, kTestDevice, nullptr};
  CHECK_FALSE(vkutil::isPipelineCacheAcceptable(blob, noUuid));
}

// ---- path derivation -------------------------------------------------------

TEST_CASE("pipelineCachePathIn namespaces the file by app name") {
  const fs::path dir = "C:/cache-root";
  const auto path = vkutil::pipelineCachePathIn(dir, "MyApp");

  CHECK(path.parent_path().filename() == "MyApp");
  CHECK(path.filename() == "pipeline_cache.bin");
  CHECK(path.parent_path().parent_path() == dir);
}

TEST_CASE("defaultCacheDir returns the platform cache directory") {
  // The exact platform variables are an implementation detail, but the
  // documented contract (LOCALAPPDATA / ~/Library/Caches / XDG_CACHE_HOME or
  // ~/.cache) is checkable by controlling them.
#if defined(_WIN32)
  const ScopedEnvVar localAppData("LOCALAPPDATA",
                                  std::string("C:/Users/test/AppData/Local"));
  const auto dir = vkutil::defaultCacheDir();
  REQUIRE(dir.has_value());
  CHECK(*dir == fs::path("C:/Users/test/AppData/Local"));

  {
    const ScopedEnvVar noLocalAppData("LOCALAPPDATA", std::nullopt);
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
#elif defined(__APPLE__)
  const ScopedEnvVar home("HOME", std::string("/Users/test"));
  const auto dir = vkutil::defaultCacheDir();
  REQUIRE(dir.has_value());
  CHECK(*dir == fs::path("/Users/test") / "Library" / "Caches");

  {
    const ScopedEnvVar noHome("HOME", std::nullopt);
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
#else
  const ScopedEnvVar xdg("XDG_CACHE_HOME",
                         std::string("/tmp/vulkanwindow-xdg-cache"));
  const ScopedEnvVar home("HOME", std::string("/home/test"));
  {
    const auto dir = vkutil::defaultCacheDir();
    REQUIRE(dir.has_value());
    CHECK(*dir == fs::path("/tmp/vulkanwindow-xdg-cache"));
  }

  // An empty XDG_CACHE_HOME is not a usable cache directory; the documented
  // fallback is $HOME/.cache.
  {
    const ScopedEnvVar emptyXdg("XDG_CACHE_HOME", std::string(""));
    const auto dir = vkutil::defaultCacheDir();
    REQUIRE(dir.has_value());
    CHECK(*dir == fs::path("/home/test") / ".cache");
  }

  // With neither variable there is no platform location to report.
  {
    const ScopedEnvVar noXdg("XDG_CACHE_HOME", std::nullopt);
    const ScopedEnvVar noHome("HOME", std::nullopt);
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
#endif
}

TEST_CASE("defaultCacheDir ignores locations that are not absolute paths") {
  // A relative (or empty) value would resolve against the current working
  // directory, which is whatever directory the program was started in — not a
  // per-user cache. Such a value must be treated as unset, never returned.
#if defined(_WIN32)
  {
    const ScopedEnvVar relative("LOCALAPPDATA", std::string("AppData/Local"));
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
#elif defined(__APPLE__)
  {
    const ScopedEnvVar relative("HOME", std::string("Users/test"));
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
  {
    const ScopedEnvVar empty("HOME", std::string(""));
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
#else
  // The XDG base-directory spec: a relative XDG_CACHE_HOME is invalid and
  // must be ignored, so the documented fallback ($HOME/.cache) applies.
  {
    const ScopedEnvVar relativeXdg("XDG_CACHE_HOME", std::string("cache"));
    const ScopedEnvVar home("HOME", std::string("/home/test"));
    const auto dir = vkutil::defaultCacheDir();
    REQUIRE(dir.has_value());
    CHECK(*dir == fs::path("/home/test") / ".cache");
  }
  // A relative or empty HOME is no better.
  {
    const ScopedEnvVar noXdg("XDG_CACHE_HOME", std::nullopt);
    const ScopedEnvVar relativeHome("HOME", std::string("home/test"));
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
  {
    const ScopedEnvVar noXdg("XDG_CACHE_HOME", std::nullopt);
    const ScopedEnvVar emptyHome("HOME", std::string(""));
    CHECK_FALSE(vkutil::defaultCacheDir().has_value());
  }
#endif
}

TEST_CASE("defaultPipelineCachePath namespaces the file by app name") {
#if defined(_WIN32)
  const ScopedEnvVar env("LOCALAPPDATA",
                         std::string("C:/Users/test/AppData/Local"));
  const fs::path expectedDir = fs::path("C:/Users/test/AppData/Local");
#elif defined(__APPLE__)
  const ScopedEnvVar env("HOME", std::string("/Users/test"));
  const fs::path expectedDir = fs::path("/Users/test") / "Library" / "Caches";
#else
  const ScopedEnvVar env("XDG_CACHE_HOME",
                         std::string("/tmp/vulkanwindow-xdg-cache"));
  const fs::path expectedDir = fs::path("/tmp/vulkanwindow-xdg-cache");
#endif

  const auto path = vkutil::defaultPipelineCachePath("My App 1.0");
  REQUIRE(path.has_value());
  CHECK(*path == expectedDir / "My App 1.0" / "pipeline_cache.bin");
  CHECK(path->parent_path().filename() == "My App 1.0");
  CHECK(path->filename() == "pipeline_cache.bin");
}

TEST_CASE(
    "defaultPipelineCachePath reports no path without a per-user cache "
    "directory") {
  // No platform cache location: the documented answer is "no path", so the
  // caller runs without persistence. There is deliberately no fallback to the
  // current working directory — the blob loaded from the cache file is handed
  // to the driver, and the directory a program was started in is not
  // necessarily the user's own.
#if defined(_WIN32)
  const ScopedEnvVar env("LOCALAPPDATA", std::nullopt);
#elif defined(__APPLE__)
  const ScopedEnvVar env("HOME", std::nullopt);
#else
  const ScopedEnvVar xdg("XDG_CACHE_HOME", std::nullopt);
  const ScopedEnvVar home("HOME", std::nullopt);
#endif

  // Run from a scratch directory so a regression that reintroduces the
  // fallback is caught by the directory staying empty, not just by the
  // optional's state.
  const TempDir tmp;
  const ScopedCurrentPath cwd(tmp.path());

  CHECK_FALSE(vkutil::defaultPipelineCachePath("MyApp").has_value());
  CHECK(fs::is_empty(tmp.path()));
}

// ---- readFileFully / writeFileAtomically -----------------------------------

TEST_CASE("readFileFully reports missing and empty files as no data") {
  const TempDir tmp;

  CHECK_FALSE(vkutil::readFileFully(tmp.path() / "absent.bin").has_value());

  const fs::path empty = tmp.path() / "empty.bin";
  { std::ofstream(empty, std::ios::binary); }
  CHECK_FALSE(vkutil::readFileFully(empty).has_value());
}

TEST_CASE("writeFileAtomically round-trips through readFileFully") {
  const TempDir tmp;
  const fs::path target = tmp.path() / "nested" / "cache.bin";
  const auto blob = makeValidCacheBlob();

  REQUIRE(vkutil::writeFileAtomically(target, blob));
  CHECK(fs::exists(target));

  const auto readBack = vkutil::readFileFully(target);
  REQUIRE(readBack.has_value());
  CHECK(*readBack == blob);
}

TEST_CASE("writeFileAtomically replaces an existing file and leaves no temp") {
  const TempDir tmp;
  const fs::path target = tmp.path() / "cache.bin";

  REQUIRE(vkutil::writeFileAtomically(target, makeValidCacheBlob(0xAA)));
  const std::vector<std::byte> replacement(64, std::byte{0x7F});
  REQUIRE(vkutil::writeFileAtomically(target, replacement));

  const auto readBack = vkutil::readFileFully(target);
  REQUIRE(readBack.has_value());
  CHECK(*readBack == replacement);

  // The temp-then-rename dance must not leave the sibling behind.
  for (const auto &entry : fs::directory_iterator(tmp.path())) {
    CHECK(entry.path().filename().string().find(".tmp.") == std::string::npos);
  }
}

TEST_CASE("writeFileAtomically handles a bare relative path") {
  // A caller may hand writeFileAtomically a bare filename it derived itself —
  // a path whose parent_path() is EMPTY. (The library's own default path is
  // always absolute; this is the public function's contract.)
  // fs::create_directories("") sets EINVAL on that empty path; the error_code
  // overload does not throw, so this must still write successfully rather than
  // aborting or losing the save. Run from a scratch dir so it lands somewhere
  // disposable.
  const TempDir tmp;
  const fs::path previous = fs::current_path();
  fs::current_path(tmp.path());

  const auto blob = makeValidCacheBlob();
  const bool wrote = vkutil::writeFileAtomically(fs::path{"cache.bin"}, blob);

  fs::current_path(previous);

  CHECK(wrote);
  const auto readBack = vkutil::readFileFully(tmp.path() / "cache.bin");
  REQUIRE(readBack.has_value());
  CHECK(*readBack == blob);
}

TEST_CASE("writeFileAtomically replaces the contents completely") {
  // Contract check for the crash-safe write: after it returns, the target holds
  // exactly the new blob (no stale tail from the previous file) and no temp
  // file survives.
  //
  // Coverage limit, stated plainly because the name of this case used to imply
  // more: this does NOT verify that a reader never observes a partial file.
  // That was attempted two ways and neither works:
  //
  //  - A threaded observer is both flaky (the write usually finishes before the
  //    next sample, so the observation count is 0) and weak (a direct write
  //    that happens to complete is indistinguishable from an atomic one).
  //  - Blocking the temp path, making the target read-only, and taking an
  //    exclusive lock were each tried as a deterministic discriminator. All
  //    three make BOTH a temp+rename write and a direct write fail, so none of
  //    them separates the two implementations.
  //
  // The atomicity guarantee therefore rests on the implementation being a
  // temp-then-rename (see writeFileAtomically in PipelineCacheStore.h) rather
  // than on any test here. What is asserted below does catch the realistic
  // regression: a write that truncates or appends in place instead of
  // replacing.
  const TempDir tmp;
  const fs::path target = tmp.path() / "cache.bin";

  // Start from a pre-existing, differently-sized file so a stale remainder
  // would be visible if the write truncated in place instead of replacing.
  const std::vector<std::byte> oldContents(4096, std::byte{0x11});
  REQUIRE(vkutil::writeFileAtomically(target, oldContents));
  REQUIRE(fs::file_size(target) == oldContents.size());

  const std::vector<std::byte> newContents(64, std::byte{0x22});
  CHECK(vkutil::writeFileAtomically(target, newContents));

  // Exactly the new blob: not appended, not partially overwritten, no stale
  // tail.
  const auto readBack = vkutil::readFileFully(target);
  REQUIRE(readBack.has_value());
  CHECK(*readBack == newContents);
  CHECK(fs::file_size(target) == newContents.size());

  // And the directory holds only the target: the temp was renamed away, never
  // left behind.
  size_t entries = 0;
  for (const auto &entry : fs::directory_iterator(tmp.path())) {
    (void)entry;
    ++entries;
  }
  CHECK(entries == 1);
}

TEST_CASE(
    "writeFileAtomically reports a failed flush instead of publishing a "
    "truncated file") {
#if defined(_WIN32)
  // No equivalent of RLIMIT_FSIZE to make a write fail on demand.
  return;
#else
  // The blob is smaller than a stream buffer, so none of it reaches the OS
  // until the stream is flushed when it is closed — which is where the size
  // limit below makes the write fail. A writer that only checks the stream
  // after write() (and lets the destructor close it) never sees that error: it
  // goes on to rename a 16-byte file into place and reports success. A
  // truncated cache with an intact header would then be handed to the driver
  // on the next run.
  const TempDir tmp;
  const fs::path target = tmp.path() / "cache.bin";
  const std::vector<std::byte> blob(256, std::byte{0x5A});

  bool limited = false;
  bool wrote = true;
  {
    const ScopedFileSizeLimit limit(16);
    limited = limit.active();
    if (limited) {
      wrote = vkutil::writeFileAtomically(target, blob);
    }
  }
  if (!limited) {
    MESSAGE("could not lower RLIMIT_FSIZE; flush-failure assertion skipped");
    return;
  }

  CHECK_FALSE(wrote);
  CHECK_FALSE(fs::exists(target));  // nothing was published
  // ...and the temp file was cleaned up rather than left behind.
  CHECK(fs::is_empty(tmp.path()));
#endif
}

// ---- sweepStaleTemps -------------------------------------------------------

TEST_CASE("sweepStaleTemps removes old temps and keeps recent ones") {
  const TempDir tmp;
  const fs::path target = tmp.path() / "pipeline_cache.bin";

  const fs::path stale = tmp.path() / "pipeline_cache.bin.tmp.1234";
  const fs::path fresh = tmp.path() / "pipeline_cache.bin.tmp.5678";
  const fs::path unrelated = tmp.path() / "someone-elses-file.bin";
  for (const auto &p : {stale, fresh, unrelated}) {
    std::ofstream(p, std::ios::binary) << "x";
  }

  // Backdate the "stale" temp beyond the threshold. The clock used by
  // last_write_time is not the system clock, so shift it relatively.
  const auto oldMtime = fs::last_write_time(stale) - std::chrono::hours(1);
  fs::last_write_time(stale, oldMtime);

  vkutil::sweepStaleTemps(target, std::chrono::seconds(60));

  CHECK_FALSE(fs::exists(stale));  // old temp: swept
  CHECK(fs::exists(fresh));        // recent: possibly a live writer
  CHECK(fs::exists(unrelated));    // never ours to delete
}

TEST_CASE("sweepStaleTemps tolerates a missing directory") {
  const TempDir tmp;
  // Must not throw or crash when the cache directory doesn't exist yet.
  CHECK_NOTHROW(vkutil::sweepStaleTemps(tmp.path() / "not-created" / "c.bin"));
}

// ---- PipelineCacheStore ----------------------------------------------------

TEST_CASE("PipelineCacheStore load returns nullopt when no file exists") {
  const TempDir tmp;
  const vkutil::PipelineCacheStore store(tmp.path() / "absent.bin");
  const auto uuid = testUuid();

  CHECK_FALSE(store.load(identityFor(uuid)).has_value());
}

TEST_CASE("PipelineCacheStore load sweeps stale temp files beside the cache") {
  const TempDir tmp;
  const fs::path cachePath = tmp.path() / "pipeline_cache.bin";
  const fs::path stale = tmp.path() / "pipeline_cache.bin.tmp.1234";
  const fs::path fresh = tmp.path() / "pipeline_cache.bin.tmp.5678";
  for (const auto &path : {stale, fresh}) {
    std::ofstream(path, std::ios::binary) << "x";
  }
  fs::last_write_time(stale,
                      fs::last_write_time(stale) - std::chrono::hours(1));

  // The documented side effect of load() is that a crashed save's temp file is
  // cleaned up on the next run; the cache file itself need not exist.
  const vkutil::PipelineCacheStore store(cachePath);
  CHECK_FALSE(store.load(identityFor(testUuid())).has_value());

  CHECK_FALSE(fs::exists(stale));  // old temp: swept by load()
  CHECK(fs::exists(fresh));        // recent: possibly a live writer
}

TEST_CASE("PipelineCacheStore load sweeps CWD temps for a bare relative path") {
  // A store constructed on a bare relative path (one a caller derived itself;
  // the library's default path is always absolute) has an empty parent_path(),
  // yet its temp files still live in the current working directory and must be
  // swept there.
  const TempDir tmp;
  const ScopedCurrentPath cwd(tmp.path());
  const fs::path stale = tmp.path() / "pipeline_cache.bin.tmp.4242";
  { std::ofstream(stale, std::ios::binary) << "x"; }
  fs::last_write_time(stale,
                      fs::last_write_time(stale) - std::chrono::hours(1));

  const vkutil::PipelineCacheStore store(fs::path{"pipeline_cache.bin"});
  CHECK_FALSE(store.load(identityFor(testUuid())).has_value());

  CHECK_FALSE(fs::exists(stale));
}

TEST_CASE("PipelineCacheStore round-trips a cache for the same device") {
  const TempDir tmp;
  const vkutil::PipelineCacheStore store(tmp.path() / "cache.bin");
  const auto blob = makeValidCacheBlob();
  const auto uuid = testUuid();

  REQUIRE(store.save(blob));

  const auto loaded = store.load(identityFor(uuid));
  REQUIRE(loaded.has_value());
  CHECK(*loaded == blob);
}

TEST_CASE(
    "PipelineCacheStore load rejects a cache for a different driver UUID") {
  const TempDir tmp;
  const vkutil::PipelineCacheStore store(tmp.path() / "cache.bin");
  const auto blob = makeValidCacheBlob();
  REQUIRE(store.save(blob));

  // A different driver UUID for the same hardware must not reuse the blob.
  const auto otherUuid = testUuid(0x01);
  CHECK_FALSE(store.load(identityFor(otherUuid)).has_value());
}

TEST_CASE("PipelineCacheStore save rejects empty data") {
  const TempDir tmp;
  const vkutil::PipelineCacheStore store(tmp.path() / "cache.bin");

  CHECK_FALSE(store.save(std::span<const std::byte>{}));
  CHECK_FALSE(fs::exists(store.path()));
}

TEST_CASE("PipelineCacheStore exposes the configured path") {
  const TempDir tmp;
  const fs::path expected = tmp.path() / "cache.bin";
  const vkutil::PipelineCacheStore store(expected);

  CHECK(store.path() == expected);
}
