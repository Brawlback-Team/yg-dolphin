// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

namespace Common
{
struct SDImageFile;
}

namespace Orca
{
// A read-only FAT32 device. The session owns the layout across IOS reopens and rollback loads.
// Only the emulation thread reads it once boot has finished.
class FolderSD final
{
public:
  static std::shared_ptr<FolderSD> Build(std::span<const Common::SDImageFile> files, u64 size,
                                         u32 cluster_bytes, u8 fats, std::string* error);
  static std::shared_ptr<FolderSD>
  OpenProjectPlus(const std::string& directory, std::string_view release_hash, std::string* error);
  ~FolderSD();
  u64 Size() const;
  const std::string& Hash() const;
  bool Read(u64 offset, std::span<u8> out);

private:
  struct Impl;
  explicit FolderSD(u64 size);
  std::unique_ptr<Impl> m_impl;
};
}  // namespace Orca
