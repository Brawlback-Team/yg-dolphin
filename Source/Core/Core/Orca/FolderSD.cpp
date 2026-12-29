// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/FolderSD.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <system_error>
#include <vector>

#include <fmt/format.h>
#include <xxh3.h>

// clang-format off
#include "ff.h"
#include "diskio.h"
// clang-format on

#include "Common/FatFsUtil.h"
#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Core/Orca/Mod.h"

namespace Orca
{
namespace
{
constexpr size_t SECTOR = 512;
constexpr size_t PAGE = 64 * 1024;
constexpr size_t CACHE_PAGES = 32;
// Refilling a page opens every file in it, which showed as waits of up to 15 ms on loading screens.
// The boot check reads all pages anyway, so keep those that hold this many files (12 MB for
// Project+), up to a limit for a pack with thousands of tiny files.
constexpr int KEEP_FROM_FILES = 3;
constexpr size_t KEEP_MAX_PAGES = (64 << 20) / PAGE;

// The legacy INIs pin the official raw images. Their FAT timestamps and directory order
// differ from a deterministic pack of exactly the same files. Pin both layouts separately.
struct ProjectPlusCard
{
  std::string_view release;
  std::string_view raw_hash;
  std::string_view folder_hash;
};
constexpr ProjectPlusCard PROJECT_PLUS_CARDS[] = {
    {"3.2", "5293a846d4de6139fd3ccd61faa9ac8d", "0615853dd38b01c51a3608d0199fa966"},
    {"3.2.1b", "5a9d851ea39afcbe15a1d17e8e42cf5d", "1ce415b8686bb848d45679e6e5832e8d"},
};
constexpr u64 PROJECT_PLUS_BYTES = 2'097'152'000;
}  // namespace

struct FolderSD::Impl final : Common::FatFsCallbacks
{
  explicit Impl(u64 bytes) : size(bytes) {}

  // FatFs writes only boot records, FATs and directories. Unallocated regions and file
  // padding read as zero, just like a newly created and resized image.
  const u64 size;
  std::map<u64, std::array<u8, SECTOR>> metadata;
  std::vector<Common::SDFileExtent> files;
  std::string hash;
  std::vector<XXH128_hash_t> page_hashes;
  struct Page
  {
    u64 offset = ~u64{0};
    std::array<u8, PAGE> data;
  };
  std::array<Page, CACHE_PAGES> cache;

  u32 GetCurrentTimeFAT() override { return 0; }

  int DiskIOCtl(u8, u8 cmd, void* buffer) override
  {
    if (cmd == GET_SECTOR_COUNT)
      *static_cast<LBA_t*>(buffer) = static_cast<LBA_t>(size / SECTOR);
    else if (cmd != CTRL_SYNC)
      return RES_PARERR;
    return RES_OK;
  }

  int DiskRead(u8, u8* buffer, u32 sector, unsigned int count) override
  {
    if (u64{sector} + count > size / SECTOR)
      return RES_PARERR;
    ReadMetadata(u64{sector} * SECTOR, {buffer, count * SECTOR});
    return RES_OK;
  }

  int DiskWrite(u8, const u8* buffer, u32 sector, unsigned int count) override
  {
    if (u64{sector} + count > size / SECTOR)
      return RES_PARERR;
    for (unsigned int i = 0; i < count; ++i)
      std::memcpy(metadata[(u64{sector} + i) * SECTOR].data(), buffer + i * SECTOR, SECTOR);
    return RES_OK;
  }

  // Both FatFs and the page reader request whole sectors.
  void ReadMetadata(u64 offset, std::span<u8> out) const
  {
    std::ranges::fill(out, 0);
    for (auto it = metadata.lower_bound(offset);
         it != metadata.end() && it->first < offset + out.size(); ++it)
    {
      std::memcpy(out.data() + (it->first - offset), it->second.data(), SECTOR);
    }
  }

  // Preserve one open handle across consecutive pages of large files during the boot scan.
  struct Reader
  {
    const Common::SDFileExtent* extent = nullptr;
    File::IOFile file;
  };

  // Pages with many small files, by offset, as the boot check read them.
  std::map<u64, std::vector<u8>> kept_pages;

  int FilesInPage(u64 offset) const
  {
    int count = 0;
    for (auto it = std::ranges::upper_bound(files, offset, {},
                                            [](const auto& f) { return f.offset + f.size; });
         it != files.end() && it->offset < offset + PAGE; ++it)
    {
      ++count;
    }
    return count;
  }

  bool FillPage(u64 offset, std::span<u8> out, Reader& reader) const
  {
    ReadMetadata(offset, out);
    auto it = std::ranges::upper_bound(files, offset, {},
                                       [](const auto& f) { return f.offset + f.size; });
    for (; it != files.end() && it->offset < offset + out.size(); ++it)
    {
      if (reader.extent != &*it)
      {
        if (!reader.file.Open(it->source_path, "rb") || reader.file.GetSize() != it->size)
          return false;
        reader.extent = &*it;
      }
      const u64 begin = std::max(offset, it->offset);
      const u64 end = std::min(offset + out.size(), it->offset + it->size);
      if (!reader.file.Seek(begin - it->offset, File::SeekOrigin::Begin) ||
          !reader.file.ReadBytes(out.data() + (begin - offset), end - begin))
        return false;
    }
    return true;
  }

  bool Index()
  {
    std::ranges::sort(files, {}, &Common::SDFileExtent::offset);
    u64 end = 0;
    for (const auto& file : files)
    {
      if (file.offset < end || file.offset > size || file.size > size - file.offset)
        return false;
      end = file.offset + file.size;
    }

    // Hash the complete logical card in sector order, including metadata and unused bytes.
    // This is the same key as the on-disk tree pack. Retain small per-page fingerprints so
    // later edits cannot feed different bytes to a frame or a rollback.
    XXH3_state_t* state = XXH3_createState();
    if (!state)
      return false;
    Common::ScopeGuard cleanup([&] { XXH3_freeState(state); });
    XXH3_128bits_reset(state);
    Reader reader;
    for (u64 offset = 0; offset < size; offset += PAGE)
    {
      auto data = std::span{cache.front().data}.first(std::min<u64>(PAGE, size - offset));
      if (!FillPage(offset, data, reader))
        return false;
      page_hashes.push_back(XXH3_128bits(data.data(), data.size()));
      XXH3_128bits_update(state, data.data(), data.size());
      if (kept_pages.size() < KEEP_MAX_PAGES && FilesInPage(offset) >= KEEP_FROM_FILES)
        kept_pages.emplace(offset, std::vector<u8>(data.begin(), data.end()));
    }
    const auto digest = XXH3_128bits_digest(state);
    hash = fmt::format("{:016x}{:016x}", digest.high64, digest.low64);
    return true;
  }
};

FolderSD::FolderSD(u64 size) : m_impl(std::make_unique<Impl>(size))
{
}
FolderSD::~FolderSD() = default;

u64 FolderSD::Size() const
{
  return m_impl->size;
}

const std::string& FolderSD::Hash() const
{
  return m_impl->hash;
}

bool FolderSD::Read(u64 offset, std::span<u8> out)
{
  if (offset > Size() || out.size() > Size() - offset)
    return false;
  Impl::Reader reader;
  while (!out.empty())
  {
    const u64 index = offset / PAGE;
    const u64 start = index * PAGE;
    if (const auto kept = m_impl->kept_pages.find(start); kept != m_impl->kept_pages.end())
    {
      const size_t at = static_cast<size_t>(offset - start);
      const size_t n = std::min(out.size(), kept->second.size() - at);
      std::memcpy(out.data(), kept->second.data() + at, n);
      offset += n;
      out = out.subspan(n);
      continue;
    }
    auto& page = m_impl->cache[index % CACHE_PAGES];
    if (page.offset != start)
    {
      page.offset = ~u64{0};
      auto data = std::span{page.data}.first(std::min<u64>(PAGE, Size() - start));
      if (!m_impl->FillPage(start, data, reader) ||
          !XXH128_isEqual(XXH3_128bits(data.data(), data.size()), m_impl->page_hashes[index]))
        return false;
      page.offset = start;
    }
    const size_t n = std::min(out.size(), PAGE - static_cast<size_t>(offset - start));
    std::memcpy(out.data(), page.data.data() + (offset - start), n);
    offset += n;
    out = out.subspan(n);
  }
  return true;
}

std::shared_ptr<FolderSD> FolderSD::Build(std::span<const Common::SDImageFile> files, u64 size,
                                          u32 cluster_bytes, u8 fats, std::string* error)
{
  if (size < Mod::SD_MIN_BYTES || size > Mod::SD_MAX_BYTES)
  {
    *error = "invalid SD card capacity";
    return {};
  }
  auto card = std::shared_ptr<FolderSD>(new FolderSD(size));
  if (!Common::BuildSDLayout(files, size, cluster_bytes, fats, *card->m_impl, &card->m_impl->files,
                             error))
    return {};
  if (!card->m_impl->Index())
  {
    *error = "could not read the SD folder consistently";
    return {};
  }
  return card;
}

std::shared_ptr<FolderSD> FolderSD::OpenProjectPlus(const std::string& directory,
                                                    std::string_view release_hash,
                                                    std::string* error)
{
  const auto pin = std::ranges::find(PROJECT_PLUS_CARDS, release_hash, &ProjectPlusCard::raw_hash);
  if (pin == std::end(PROJECT_PLUS_CARDS))
  {
    *error = "Orca: this profile has no verified SD folder layout";
    return {};
  }

  namespace fs = std::filesystem;
  const fs::path root = StringToPath(directory);
  std::vector<Common::SDImageFile> files;
  std::set<std::string> names;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
  {
    const auto status = it->symlink_status(ec);
    if (ec)
      break;
    std::string path = PathToString(it->path().lexically_relative(root));
#ifdef _WIN32
    UnifyPathSeparators(path);
#endif
    if (fs::is_regular_file(status) && it->path().filename() == ".DS_Store")
      continue;
    if (const auto issue = Mod::PathProblem(path))
    {
      *error = fmt::format("unsupported SD path {} ({})", path, *issue);
      return {};
    }
    std::string upper = path;
    Common::ToUpper(&upper);
    if (!names.insert(upper).second || (!fs::is_directory(status) && !fs::is_regular_file(status)))
    {
      *error = fmt::format("ambiguous or non-regular SD path {}", path);
      return {};
    }
    if (fs::is_regular_file(status))
    {
      if (files.size() == Mod::MAX_FILES)
      {
        *error = "Orca: too many files in the SD folder";
        return {};
      }
      const u64 bytes = it->file_size(ec);
      if (ec)
        break;
      files.push_back({path, PathToString(it->path()), bytes});
    }
  }
  if (ec || files.empty())
  {
    *error = fmt::format("cannot read SD folder {} ({})", directory, ec ? ec.message() : "empty");
    return {};
  }
  auto card = Build(files, PROJECT_PLUS_BYTES, 2048, 2, error);
  if (card && card->Hash() != pin->folder_hash)
  {
    *error = fmt::format("Orca: the SD folder does not match Project+ {}. Check that it contains "
                         "all files from the correct release.",
                         pin->release);
    return {};
  }
  return card;
}
}  // namespace Orca
