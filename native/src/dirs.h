#pragma once
#include <filesystem>

// Where llm keeps its files. Created on first use.
//
// Linux follows the XDG base directories. Windows uses %USERPROFILE%\.llm and not AppData: a program started from a
// packaged (MSIX) app, such as a terminal inside one, has its AppData writes redirected into the package's private
// copy, so two llm processes would see different files, and a Unix socket created there cannot be connected to
// (measured 2026-11-17: connect fails with WSAEINVAL under %LOCALAPPDATA%, works under %USERPROFILE%).
namespace llm::dirs {

std::filesystem::path config();   // permissions.json        ~/.config/llm            %USERPROFILE%\.llm\config
std::filesystem::path state();    // sessions, history, logs ~/.local/state/llm       %USERPROFILE%\.llm\state
std::filesystem::path runtime();  // the owner's socket      $XDG_RUNTIME_DIR/llm     %USERPROFILE%\.llm\run
std::filesystem::path data();     // downloaded models       ~/.local/share/llm       %USERPROFILE%\.llm\data

}  // namespace llm::dirs
