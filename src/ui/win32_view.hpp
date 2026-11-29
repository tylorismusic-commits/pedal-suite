// Pedal Suite - Win32 view host
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pedal {

struct Shared;
struct PanelState;
class Panel;

// Hosts the cairo Panel inside a child HWND.  The panel reads Shared/PanelState
// directly, so the view only has to tick it, repaint and forward input.
// Mirrors CocoaView's interface so the CLAP editor can be shared.
class Win32View {
public:
  Win32View();
  ~Win32View();
  Win32View(const Win32View&) = delete;
  Win32View& operator=(const Win32View&) = delete;

  void setContent(Panel* panel, Shared* shared, PanelState* state);
  void attach(void* parentHwnd);
  void detach();
  void resize(int width, int height);

  // Called with the paths of files dropped onto the editor.  The plug-in copies
  // them into its user folders and rescans.
  std::function<void(const std::vector<std::string>&)> onFilesDropped;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace pedal
