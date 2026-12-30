// Copyright 2023 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Based on gtest_main.cc

#ifdef __linux__
#include <alloca.h>
#include <cstddef>
#include <cstdint>
#endif

#include "Common/MsgHandler.h"
#ifdef __linux__
#include "Common/Thread.h"
#endif

#include "gtest/gtest.h"

namespace
{
bool TestMsgHandler(const char* caption, const char* text, bool yes_no, Common::MsgType style)
{
  fmt::print(stderr, "{}\n", text);
  ADD_FAILURE();
  // Return yes to any question (we don't need Dolphin to break on asserts)
  return true;
}

#ifdef __linux__
// Linux maps the main thread's stack only as it is used, and JitBase::ProtectStack can't protect a
// guard page that isn't mapped yet. Dolphin runs the JIT on a thread of its own, whose stack is
// mapped whole; the tests run it on the main thread, so map that stack first.
[[gnu::noinline]] void MapMainThreadStack()
{
  constexpr std::size_t PAGE = 4096;
  constexpr std::size_t MARGIN = 64 * 1024;
  constexpr std::size_t MAX_SIZE = 64 * 1024 * 1024;  // "ulimit -s unlimited"

  const auto [stack_addr, stack_size] = Common::GetCurrentThreadStack();
  const std::size_t left =
      reinterpret_cast<std::uintptr_t>(&stack_addr) - reinterpret_cast<std::uintptr_t>(stack_addr);
  if (stack_size > MAX_SIZE || left > stack_size || left <= MARGIN)
    return;

  const std::size_t size = left - MARGIN;
  volatile char* const pages = static_cast<volatile char*>(alloca(size));
  for (std::size_t end = size; end > 0; end -= end > PAGE ? PAGE : end)
    pages[end - 1] = 0;
}
#endif
}  // namespace

int main(int argc, char** argv)
{
  fmt::print(stderr, "Running main() from UnitTestsMain.cpp\n");
#ifdef __linux__
  MapMainThreadStack();
#endif
  Common::RegisterMsgAlertHandler(TestMsgHandler);

  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
