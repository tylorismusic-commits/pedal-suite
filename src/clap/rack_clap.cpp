// Pedal Suite — CLAP plugin
// SPDX-License-Identifier: GPL-3.0-or-later

#include <clap/all.h>
#include <clap/ext/configurable-audio-ports.h>
#include <clap/ext/draft/gain-adjustment-metering.h>

#if !defined(SUITE_MACOS_COCOA) && !defined(SUITE_WIN32)
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <cairo-xlib.h>
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/time.h>
#endif

#include <atomic>
#include <cctype>
#include <filesystem>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <cstdarg>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <thread>

#include "dsp/engine.hpp"
#include "dsp/ir_bank.hpp"
#include "midi_map.hpp"
#include "modules.hpp"
#include "params.hpp"
#include "performance.hpp"
#include "state.hpp"
#include "value_text.hpp"
#include "version.hpp"
#include "ui/geometry.hpp"
#include "ui/panel.hpp"
#if defined(SUITE_MACOS_COCOA)
#include <memory>

#include "ui/cocoa_view.hpp"
#elif defined(SUITE_WIN32)
#include <memory>

#include "ui/win32_view.hpp"
#endif

namespace pedal {
namespace {

// Set RACK_DEBUG=1 to trace the editor thread to /tmp/suiterack-ui.log.
bool debugOn() {
  static const bool on = std::getenv("RACK_DEBUG") != nullptr;
  return on;
}

void dbg(const char* fmt, ...) {
  if (!debugOn()) {
    return;
  }
#ifdef _WIN32
  char tempDir[MAX_PATH] = {};
  GetTempPathA(MAX_PATH, tempDir);
  const std::string logPath = std::string(tempDir) + "suiterack-ui.log";
  FILE* f = std::fopen(logPath.c_str(), "a");
#else
  FILE* f = std::fopen("/tmp/suiterack-ui.log", "a");
#endif
  if (!f) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(f, fmt, ap);
  va_end(ap);
  std::fputc('\n', f);
  std::fclose(f);
}

constexpr const char* kPluginId = "com.tylorismusic.pedalsuite";
constexpr const char* kPluginName = "Pedal Suite";
constexpr const char* kVendor = "tylorismusic";

std::string bundleResourceDir() {
#ifdef _WIN32
  HMODULE module = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                         GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&bundleResourceDir), &module);
  wchar_t buffer[MAX_PATH] = {};
  if (module && GetModuleFileNameW(module, buffer, MAX_PATH)) {
    const std::filesystem::path dir =
        std::filesystem::path(buffer).parent_path();
    return (dir / L"PedalSuite.resources").string();
  }
  return "PedalSuite.resources";
#else
  Dl_info info{};
  if (dladdr(reinterpret_cast<void*>(&bundleResourceDir), &info) && info.dli_fname) {
    std::string path = info.dli_fname;
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos) {
      path = path.substr(0, slash);
    }
#ifdef SUITE_MACOS_COCOA
    // Resources live in Contents/Resources, next to Contents/MacOS.
    return path + "/../Resources/PedalSuite.resources";
#else
    return path + "/PedalSuite.resources";
#endif
  }
  return "PedalSuite.resources";
#endif
}

// ---------------------------------------------------------------------------
// Editor.  On Linux an X11 window owns the Cairo surface and runs its own
// thread so the host's audio and main threads are never blocked on drawing.
// On macOS the host supplies an NSView, and CocoaView hosts the same panel.
// ---------------------------------------------------------------------------

#if defined(SUITE_MACOS_COCOA) || defined(SUITE_WIN32)
#ifdef SUITE_MACOS_COCOA
using PlatformView = CocoaView;
#else
using PlatformView = Win32View;
#endif

class Editor {
public:
  explicit Editor(Shared& shared) : shared_(shared) {}

  std::function<void()> requestFlush;
  // Files dropped on the editor.  Set by the plug-in; the view calls it on the
  // main thread with the paths Finder handed over.
  std::function<void(const std::vector<std::string>&)> onFilesDropped;

  double scale() const { return scale_.load(std::memory_order_relaxed); }
  UiSize size() const { return sizeForScale(scale()); }

  bool open(void* parent) {
    if (!view_) {
      panel_.loadFont(bundleResourceDir());
      view_ = std::make_unique<PlatformView>();
      view_->onFilesDropped = onFilesDropped;
      view_->setContent(&panel_, &shared_, &state_);
    }
    if (parent) view_->attach(parent);
    return true;
  }

  void close() { view_.reset(); }

  void resize(double scale) {
    scale_.store(clampScale(scale), std::memory_order_relaxed);
    if (view_) {
      const UiSize s = size();
      view_->resize(static_cast<int>(s.width), static_cast<int>(s.height));
    }
  }

  ~Editor() { close(); }

private:
  Shared& shared_;
  PanelState state_;
  Panel panel_;
  std::atomic<double> scale_{1.0};
  std::unique_ptr<PlatformView> view_;
};
#else
class Editor {
public:
  explicit Editor(Shared& shared) : shared_(shared) {}

  // Called when the user changes a control, so the host can ask for a
  // process call and pick up the new values.
  std::function<void()> requestFlush;
  // Unused on X11 (drops arrive through the XDND target), but the plug-in
  // prepares the same callback for both editors.
  std::function<void(const std::vector<std::string>&)> onFilesDropped;

  double scale() const { return scale_.load(std::memory_order_relaxed); }
  UiSize size() const { return sizeForScale(scale()); }

  // Host thread: record the request only.  All Xlib calls happen on the
  // editor thread, because Xlib is not thread-safe and calling
  // XInitThreads() after the host has used Xlib is undefined behaviour
  // (that made the editor fail to load in REAPER).
  void resize(double scale) {
    scale_.store(clampScale(scale), std::memory_order_relaxed);
    resizePending_.store(true, std::memory_order_relaxed);
  }

  bool open(void* parent) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (thread_.joinable()) {
      return opened_;
    }
    parentWindow_ =
        parent ? static_cast<Window>(reinterpret_cast<uintptr_t>(parent)) : 0;
    opened_ = false;
    openFailed_ = false;
    quitting_ = false;
    thread_ = std::thread([this] { run(); });
    cv_.wait_for(lock, std::chrono::seconds(3),
                 [this] { return opened_ || openFailed_; });
    return opened_;
  }

  KeyCode lastKeyCode_ = 0;
  std::chrono::steady_clock::time_point lastKeyTime_{};

  void close() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      quitting_ = true;
    }
    if (thread_.joinable()) {
      thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    opened_ = false;
  }

  ~Editor() { close(); }

private:
  void run() {
    dbg("thread start");
    Display* dpy = XOpenDisplay(nullptr);
    dbg("display=%p", static_cast<void*>(dpy));
    if (!dpy) {
      std::lock_guard<std::mutex> lock(mutex_);
      openFailed_ = true;
      cv_.notify_all();
      return;
    }
    const int screen = DefaultScreen(dpy);
    const Window parent = parentWindow_ ? parentWindow_ : RootWindow(dpy, screen);
    UiSize current = size();

    XSetWindowAttributes attrs{};
    // Button1MotionMask is essential: PointerMotionMask only reports motion
    // with no button held, so dragging a knob would never deliver events.
    attrs.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask |
                       PointerMotionMask | Button1MotionMask | ButtonMotionMask |
                       KeyPressMask;
    const Window win =
        XCreateWindow(dpy, parent, 0, 0, current.width, current.height, 0,
                      CopyFromParent, InputOutput, CopyFromParent, CWEventMask,
                      &attrs);

    const UiSize minSize = sizeForScale(kMinUiScale);
    const UiSize maxSize = sizeForScale(kMaxUiScale);
    XSizeHints hints{};
    hints.flags = PAspect | PMinSize | PMaxSize;
    hints.min_aspect.x = hints.max_aspect.x = kPanelWidth;
    hints.min_aspect.y = hints.max_aspect.y = kPanelHeight;
    hints.min_width = static_cast<int>(minSize.width);
    hints.min_height = static_cast<int>(minSize.height);
    hints.max_width = static_cast<int>(maxSize.width);
    hints.max_height = static_cast<int>(maxSize.height);
    XSetWMNormalHints(dpy, win, &hints);
    XStoreName(dpy, win, kPluginName);
    XMapRaised(dpy, win);
    XFlush(dpy);

    panel_.loadFont(bundleResourceDir());
    {
      std::lock_guard<std::mutex> lock(mutex_);
      display_ = dpy;
      window_ = win;
      opened_ = true;
      cv_.notify_all();
    }

    // Use the window's own visual and depth.  Hosts often give the plugin a
    // parent with a non-default visual (ARGB), and cairo refuses to draw on a
    // surface whose visual does not match the drawable.
    XWindowAttributes wa{};
    XGetWindowAttributes(dpy, win, &wa);
    dbg("window=%lu depth=%d visual=%p size=%dx%d", win, wa.depth,
        static_cast<void*>(wa.visual), current.width, current.height);
    cairo_surface_t* windowSurface =
        cairo_xlib_surface_create(dpy, win, wa.visual, current.width, current.height);
    dbg("xlib surface status=%s",
        cairo_status_to_string(cairo_surface_status(windowSurface)));
    const cairo_format_t imageFormat =
        wa.depth == 32 ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24;
    cairo_surface_t* backing = nullptr;
    cairo_t* cr = nullptr;

    auto rebuildBacking = [&]() {
      if (cr) {
        cairo_destroy(cr);
        cr = nullptr;
      }
      if (backing) {
        cairo_surface_destroy(backing);
        backing = nullptr;
      }
      backing = cairo_image_surface_create(imageFormat, current.width,
                                           current.height);
      cr = cairo_create(backing);
    };
    rebuildBacking();

    while (true) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (quitting_) {
          break;
        }
      }
      const UiSize want = size();
      if (want.width != current.width || want.height != current.height) {
        current = want;
        XResizeWindow(dpy, win, current.width, current.height);
        cairo_xlib_surface_set_size(windowSurface, current.width, current.height);
        rebuildBacking();
      }
      while (XPending(dpy) > 0) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        handleEvent(ev);
      }
      panel_.tick(shared_, state_);
      cairo_save(cr);
      cairo_scale(cr, scale(), scale());
      panel_.draw(cr, shared_, state_);
      cairo_restore(cr);
      cairo_surface_flush(backing);
      cairo_t* xcr = cairo_create(windowSurface);
      cairo_set_source_surface(xcr, backing, 0, 0);
      cairo_paint(xcr);
      cairo_destroy(xcr);
      // Required: cairo's Xlib backend buffers the composite, and without
      // this flush nothing reaches the server (the window stays black).
      cairo_surface_flush(windowSurface);
      XFlush(dpy);
      static int frames = 0;
      if (debugOn() && (frames++ % 120) == 0) {
        XWindowAttributes ga;
        XGetWindowAttributes(dpy, win, &ga);
        dbg("frame %d geom=%dx%d mapped=%d", frames, ga.width, ga.height,
            ga.map_state == IsViewable);
      }
      if (requestFlush && shared_.anyDirty()) {
        requestFlush();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }

    if (cr) {
      cairo_destroy(cr);
    }
    if (backing) {
      cairo_surface_destroy(backing);
    }
    if (windowSurface) {
      cairo_surface_destroy(windowSurface);
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      display_ = nullptr;
      window_ = 0;
    }
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
  }

  // Event coordinates are physical pixels; the panel works in logical units.
  void handleEvent(const XEvent& ev) {
    const double s = scale();
    switch (ev.type) {
      case ButtonPress: {
        if (display_ && window_) {
          XSetInputFocus(display_, window_, RevertToParent, CurrentTime);
          XFlush(display_);
        }
        const bool fine = (ev.xbutton.state & ShiftMask) != 0;
        const double x = ev.xbutton.x / s;
        const double y = ev.xbutton.y / s;
        if (ev.xbutton.button == Button4) {
          panel_.wheel(shared_, state_, x, y, 1.0);
        } else if (ev.xbutton.button == Button5) {
          panel_.wheel(shared_, state_, x, y, -1.0);
        } else if (ev.xbutton.button == Button1) {
          panel_.pointerDown(shared_, state_, x, y, fine);
        } else if (ev.xbutton.button == Button3) {
          panel_.beginTextEntry(shared_, state_, x, y);
        }
        break;
      }
      case ButtonRelease:
        panel_.pointerUp(shared_, state_);
        break;
      case KeyPress: {
        char buf[8] = {};
        KeySym sym = 0;
        XKeyEvent key = ev.xkey;
        const int n = XLookupString(&key, buf, sizeof(buf), &sym, nullptr);
        if (sym == XK_Return || sym == XK_KP_Enter) {
          panel_.textKey(shared_, state_, Panel::kTextEnter, 0);
        } else if (sym == XK_Escape) {
          panel_.textKey(shared_, state_, Panel::kTextEscape, 0);
        } else if (sym == XK_BackSpace) {
          panel_.textKey(shared_, state_, Panel::kTextBackspace, 0);
        } else if (n > 0) {
          const auto now = std::chrono::steady_clock::now();
          if (ev.xkey.keycode == lastKeyCode_ &&
              now - lastKeyTime_ < std::chrono::milliseconds(60)) {
            break;
          }
          lastKeyCode_ = ev.xkey.keycode;
          lastKeyTime_ = now;
          panel_.textKey(shared_, state_, 0, buf[0]);
        }
        break;
      }
      case MotionNotify: {
        const bool fine = (ev.xmotion.state & ShiftMask) != 0;
        panel_.pointerMove(shared_, state_, ev.xmotion.x / s, ev.xmotion.y / s,
                           fine);
        break;
      }
      default:
        break;
    }
  }

  Shared& shared_;
  PanelState state_;
  Panel panel_;
  std::atomic<double> scale_{1.0};
  std::atomic<bool> resizePending_{false};
  std::mutex mutex_;
  std::condition_variable cv_;
  Display* display_ = nullptr;
  Window window_ = 0;
  Window parentWindow_ = 0;
  bool opened_ = false;
  bool openFailed_ = false;
  bool quitting_ = false;
  std::thread thread_;
};
#endif  // SUITE_MACOS_COCOA || SUITE_WIN32

// ---------------------------------------------------------------------------
// Plugin
// ---------------------------------------------------------------------------

// Audio ports the configurable-ports bookkeeping covers.  The plug-in's main
// input and output come first; the array leaves room for extra busses such as
// a sidechain.
constexpr uint32_t kMaxPorts = 4;

struct Plugin {
  clap_plugin_t plugin{};
  const clap_host_t* host = nullptr;
  Shared shared;
  Engine engine;
  Editor editor{shared};
  double sampleRate = 48000.0;
  Meters meters;
  // The host caches parameter flags, so a model change is announced with a
  // rescan.  rescan() is main-thread only, so audio-thread changes queue a
  // main-thread callback.
  std::atomic<uint32_t> reportedLatency{0xffffffffu};
  std::atomic<bool> rescanQueued{false};
  std::atomic<bool> latencyQueued{false};
  std::shared_ptr<const pedal::IrBank> irBank;
  PerformanceController performance;
  int lastIrIndex = -2;
  bool irDirty = true;
  // Set from the editor's drop handler; the audio thread reloads the banks.
  std::atomic<bool> filesChanged{false};
  std::vector<std::string> namNames;
  int lastNamIndex = -2;
  // Channel width per audio port.  Logic hides a stereo-only effect on mono
  // tracks, and clap-wrapper only learns about alternate layouts through
  // clap.configurable-audio-ports, so the busses can be narrowed here.
  std::atomic<uint32_t> inChannels[kMaxPorts] = {2, 2, 2, 2};
  std::atomic<uint32_t> outChannels[kMaxPorts] = {2, 2, 2, 2};
  // Second channel for a mono host: the rack keeps per-channel state, so
  // aliasing both sides onto one buffer would process every sample twice.
  std::vector<float> monoRight;
  std::atomic<bool> active{false};
  int reportedTypes[kSlotCount] = {-1, -1, -1, -1, -1, -1, -1, -1};
  uint8_t lastCc[128] = {};
  float reportedGr[kSlotCount] = {-1, -1, -1, -1, -1, -1, -1, -1};

  void reloadPerformance() { performance.reload(); }
  void applyPerformanceValues(const std::vector<double>& values) {
    performance.applyValues(shared, values);
  }
  void performanceBankStep(int delta) { performance.bankStep(shared, delta); }
  void performanceSetlistStep(int delta) {
    performance.setlistStep(shared, delta);
  }
  void performanceProgram(int program) { performance.program(shared, program); }

};

const char* const kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
                                 nullptr};

const clap_plugin_descriptor_t kDescriptor = {
    CLAP_VERSION,
    kPluginId,
    kPluginName,
    kVendor,
    "https://github.com/tylorismusic-commits/pedal-suite",
    "",
    "",
    kVersion,
    "Eight-slot virtual guitar and bass pedalboard.",
    kFeatures,
};

void writeName(char* dst, size_t size, const char* src) {
  std::strncpy(dst, src, size - 1);
  dst[size - 1] = '\0';
}

Plugin* self(const clap_plugin_t* p) { return static_cast<Plugin*>(p->plugin_data); }

// --- Parameters -------------------------------------------------------------

constexpr uint32_t kClapGrBase = P_COUNT;
constexpr uint32_t kClapParamCount = P_COUNT + kSlotCount;

uint32_t paramsCount(const clap_plugin_t*) { return kClapParamCount; }

bool paramsInfo(const clap_plugin_t* p, uint32_t index,
                clap_param_info_t* info) {
  if (index >= kClapParamCount) {
    return false;
  }
  std::memset(info, 0, sizeof(*info));
  info->id = index;

  if (index >= kClapGrBase) {
    const int slot = static_cast<int>(index - kClapGrBase) + 1;
    char name[32];
    std::snprintf(name, sizeof(name), "Slot %d GR", slot);
    writeName(info->name, sizeof(info->name), name);
    writeName(info->module, sizeof(info->module), "Meter");
    info->flags = CLAP_PARAM_IS_READONLY;
    info->min_value = 0.0;
    info->max_value = 60.0;
    info->default_value = 0.0;
    return true;
  }

  const ParamSpec& s = kParamSpecs[index];
  info->flags = CLAP_PARAM_IS_AUTOMATABLE;
  if (index == P_BYPASS) {
    info->flags |= CLAP_PARAM_IS_BYPASS;
  }
  if (s.stepped) info->flags |= CLAP_PARAM_IS_STEPPED;
  if (s.hidden) info->flags |= CLAP_PARAM_IS_HIDDEN;
  // Power is a normal parameter.  It must NOT be flagged CLAP_PARAM_IS_BYPASS:
  // hosts then treat it with inverted semantics (0 = not bypassed) and write 0
  // at load, which would switch the effect off.  Host FX bypass is
  // separate and handled by the host itself.
  writeName(info->name, sizeof(info->name), s.name);
  writeName(info->module, sizeof(info->module), s.module);
  info->min_value = s.min;
  info->max_value = s.max;
  info->default_value = s.def;

  if (index >= P_SLOT0_TYPE &&
      index < P_SLOT0_TYPE + kSlotStride * kSlotCount) {
    const int slot =
        static_cast<int>((index - P_SLOT0_TYPE) / kSlotStride);
    const int offset =
        static_cast<int>((index - P_SLOT0_TYPE) % kSlotStride);
    char slotName[32];
    std::snprintf(slotName, sizeof(slotName), "Slot %d", slot + 1);
    if (offset == kSlotOffsetType) {
      writeName(info->name, sizeof(info->name), "Module Type");
      writeName(info->module, sizeof(info->module), slotName);
      info->flags |= CLAP_PARAM_IS_STEPPED;
    } else if (offset >= kSlotOffsetC0) {
      const int control = offset - kSlotOffsetC0;
      const int type = static_cast<int>(
          self(p)->shared.get(slotParam(slot, kSlotOffsetType)) + 0.5);
      const ModuleDesc* module = moduleDesc(type);
      const ControlDesc* desc = controlFor(*module, control);
      char moduleName[96];
      if (desc) {
        std::snprintf(moduleName, sizeof(moduleName), "Slot %d · %s",
                      slot + 1, module->name);
        writeName(info->name, sizeof(info->name), desc->name);
        info->flags &= ~CLAP_PARAM_IS_HIDDEN;
        if (desc->stepped || desc->toggled) {
          info->flags |= CLAP_PARAM_IS_STEPPED;
        }
        info->default_value = defaultControlValue(module->id, control);
      } else {
        char unused[40];
        std::snprintf(unused, sizeof(unused), "Unused Control %d", control + 1);
        std::snprintf(moduleName, sizeof(moduleName), "Slot %d · %s",
                      slot + 1, module->name);
        writeName(info->name, sizeof(info->name), unused);
        info->flags |= CLAP_PARAM_IS_HIDDEN;
      }
      writeName(info->module, sizeof(info->module), moduleName);
    } else {
      writeName(info->module, sizeof(info->module), slotName);
    }
  }
  return true;
}

bool paramsValue(const clap_plugin_t* p, clap_id id, double* value) {
  if (id < P_COUNT) {
    *value = self(p)->shared.get(id);
    return true;
  }
  if (id >= kClapGrBase && id < kClapParamCount) {
    *value = self(p)->shared.slotGrDb[id - kClapGrBase].load(
        std::memory_order_relaxed);
    return true;
  }
  return false;
}

namespace {

} // namespace

// Hosts show these strings in their generic parameter lists.  Without them
// every control reads as a bare number ("0.50") and you cannot tell what you
// are selecting.
bool paramsValueToText(const clap_plugin_t* p, clap_id id, double value,
                       char* out, uint32_t size) {
  if (id >= kClapGrBase && id < kClapParamCount) {
    std::snprintf(out, size, "%.1f dB", value);
    return true;
  }
  if (id >= P_COUNT) return false;
  const std::string text = formatParamValue(self(p)->shared, id, value);
  std::snprintf(out, size, "%s", text.c_str());
  return true;
}

bool paramsTextToValue(const clap_plugin_t* p, clap_id id, const char* text,
                       double* value) {
  if (!text || id >= P_COUNT) {
    return false;
  }
  return parseParamValue(self(p)->shared, id, text, value);
}

void applyEvents(Plugin* s, const clap_input_events_t* in) {
  const uint32_t count = in->size(in);
  for (uint32_t i = 0; i < count; ++i) {
    const clap_event_header_t* hdr = in->get(in, i);
    if (hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) {
      continue;
    }
    if (hdr->type == CLAP_EVENT_PARAM_VALUE) {
      const auto* pv = reinterpret_cast<const clap_event_param_value_t*>(hdr);
      // A pending UI change wins over the host's cached value: hosts that
      // resend their whole parameter set each block would otherwise undo a
      // preset (or a knob move) before we could send it back.
      if (pv->param_id < P_COUNT && !s->shared.isDirty(pv->param_id)) {
        s->shared.setFromHost(pv->param_id, pv->value);
      }
    }
  }
}

// Sends the values the editor changed back to the host, so they can be
// automated and recorded.
void emitDirty(Plugin* s, const clap_output_events_t* out) {
  if (!out) {
    return;
  }
  for (uint32_t p = 0; p < P_COUNT; ++p) {
    if (!s->shared.takeDirty(p)) {
      continue;
    }
    clap_event_param_value_t ev{};
    ev.header.size = sizeof(ev);
    ev.header.time = 0;
    ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.header.flags = 0;
    ev.param_id = p;
    ev.note_id = -1;
    ev.port_index = -1;
    ev.channel = -1;
    ev.key = -1;
    ev.value = s->shared.get(p);
    out->try_push(out, &ev.header);
  }
}

void emitGr(Plugin* s, const clap_output_events_t* out) {
  if (!out) return;
  for (int i = 0; i < kSlotCount; ++i) {
    const float gr = s->meters.slotGrDb[i];
    if (std::fabs(gr - s->reportedGr[i]) < 0.05f) continue;
    s->reportedGr[i] = gr;
    clap_event_param_value_t ev{};
    ev.header.size = sizeof(ev);
    ev.header.time = 0;
    ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    ev.header.type = CLAP_EVENT_PARAM_VALUE;
    ev.param_id = kClapGrBase + static_cast<uint32_t>(i);
    ev.note_id = -1;
    ev.port_index = -1;
    ev.channel = -1;
    ev.key = -1;
    ev.value = gr;
    out->try_push(out, &ev.header);
  }
}

void paramsFlush(const clap_plugin_t* p, const clap_input_events_t* in,
                 const clap_output_events_t* out) {
  Plugin* s = self(p);
  if (in) {
    applyEvents(s, in);
  }
  emitDirty(s, out);
}

const clap_plugin_params_t kParamsExt = {
    paramsCount, paramsInfo, paramsValue, paramsValueToText, paramsTextToValue,
    paramsFlush,
};

// --- State ------------------------------------------------------------------

bool stateSave(const clap_plugin_t* p, const clap_ostream_t* stream) {
  Plugin* s = self(p);
  const std::vector<uint8_t> blob =
      serializeState(s->shared, s->editor.scale());
  const char* data = reinterpret_cast<const char*>(blob.data());
  size_t size = blob.size();
  while (size > 0) {
    const int64_t n = stream->write(stream, data, size);
    if (n <= 0) return false;
    data += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

bool stateLoad(const clap_plugin_t* p, const clap_istream_t* stream) {
  Plugin* s = self(p);
  std::vector<uint8_t> blob;
  char buffer[4096];
  while (true) {
    const int64_t n = stream->read(stream, buffer, sizeof(buffer));
    if (n < 0) return false;
    if (n == 0) break;
    blob.insert(blob.end(), buffer, buffer + n);
    if (blob.size() > 1024 * 1024) return false;
  }
  double scale = 0.0;
  if (!deserializeState(blob.data(), blob.size(), s->shared, &scale)) {
    return false;
  }
  if (scale > 0.0) {
    s->editor.resize(scale);
  }
  return true;
}

const clap_plugin_state_t kStateExt = {stateSave, stateLoad};

// --- Note ports -------------------------------------------------------------

uint32_t notePortsCount(const clap_plugin_t*, bool isInput) {
  return isInput ? 1 : 0;
}

bool notePortsInfo(const clap_plugin_t*, uint32_t index, bool isInput,
                   clap_note_port_info_t* info) {
  if (!isInput || index != 0) return false;
  std::memset(info, 0, sizeof(*info));
  info->id = 0;
  info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
  info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
  writeName(info->name, sizeof(info->name), "MIDI In");
  return true;
}

const clap_plugin_note_ports_t kNotePortsExt = {notePortsCount, notePortsInfo};

// --- Audio ports ------------------------------------------------------------

uint32_t audioPortsCount(const clap_plugin_t*, bool isInput) {
  return isInput ? 1 : 1;
}

bool audioPortsInfo(const clap_plugin_t* p, uint32_t index, bool isInput,
                    clap_audio_port_info_t* info) {
  if (index != 0) {
    return false;
  }
  const Plugin* s = self(p);
  const uint32_t channels =
      s ? (isInput ? s->inChannels[index] : s->outChannels[index])
              .load(std::memory_order_relaxed)
        : 2u;
  std::memset(info, 0, sizeof(*info));
  info->channel_count = channels;
  info->port_type = channels == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
  info->in_place_pair = CLAP_INVALID_ID;

  if (isInput) {
    info->id = 0;
    writeName(info->name, sizeof(info->name), "Input");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    return true;
  }
  info->id = 1;
  writeName(info->name, sizeof(info->name), "Output");
  info->flags = CLAP_AUDIO_PORT_IS_MAIN;
  return true;
}

const clap_plugin_audio_ports_t kAudioPortsExt = {audioPortsCount, audioPortsInfo};

// Mono and stereo main busses.  A host that only offers effects matching the
// track width (Logic) hides a stereo-only plug-in on mono tracks, and
// clap-wrapper discovers alternate layouts only through this extension: it
// probes every width pair once per instance and advertises what the plug-in
// accepts.  Extra busses may follow the main pair; the DSP reads channel_count
// from the buffer, so it copes with either width.
bool configurableCanApply(
    const clap_plugin_t* p,
    const clap_audio_port_configuration_request_t* requests, uint32_t count) {
  const Plugin* s = self(p);
  if (!s || !requests || count == 0) {
    return false;
  }
  bool sawIn = false, sawOut = false;
  uint32_t mainIn = 0, mainOut = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const auto& r = requests[i];
    if (r.port_index >= kMaxPorts || r.channel_count == 0 ||
        r.channel_count > 8) {
      return false;
    }
    if (r.port_index != 0) {
      continue;  // sidechain, reference
    }
    (r.is_input ? mainIn : mainOut) = r.channel_count;
    (r.is_input ? sawIn : sawOut) = true;
  }
  return !(sawIn && sawOut) || mainIn == mainOut;
}

bool configurableApply(const clap_plugin_t* p,
                       const clap_audio_port_configuration_request_t* requests,
                       uint32_t count) {
  if (!configurableCanApply(p, requests, count)) {
    return false;
  }
  Plugin* s = self(p);
  for (uint32_t i = 0; i < count; ++i) {
    const auto& r = requests[i];
    auto& slot = r.is_input ? s->inChannels[r.port_index]
                            : s->outChannels[r.port_index];
    slot.store(r.channel_count, std::memory_order_relaxed);
  }
  return true;
}

const clap_plugin_configurable_audio_ports_t kConfigurablePortsExt = {
    configurableCanApply, configurableApply};


// --- GUI --------------------------------------------------------------------

bool guiIsApiSupported(const clap_plugin_t*, const char* api, bool isFloating) {
#ifdef SUITE_MACOS_COCOA
  (void)isFloating;
  return api && std::strcmp(api, CLAP_WINDOW_API_COCOA) == 0;
#elif defined(SUITE_WIN32)
  (void)isFloating;
  return api && std::strcmp(api, CLAP_WINDOW_API_WIN32) == 0;
#else
  return !isFloating && api && std::strcmp(api, CLAP_WINDOW_API_X11) == 0;
#endif
}

bool guiGetPreferredApi(const clap_plugin_t*, const char** api, bool* isFloating) {
#ifdef SUITE_MACOS_COCOA
  *api = CLAP_WINDOW_API_COCOA;
#elif defined(SUITE_WIN32)
  *api = CLAP_WINDOW_API_WIN32;
#else
  *api = CLAP_WINDOW_API_X11;
#endif
  *isFloating = false;
  return true;
}

bool guiCreate(const clap_plugin_t*, const char*, bool) { return true; }

void guiDestroy(const clap_plugin_t* p) {
  Plugin* s = self(p);
  s->editor.close();
  s->reloadPerformance();
  s->shared.editorOpen.store(false, std::memory_order_release);
}

// X11 embedding uses physical pixels, so the host does not set a scale.
bool guiSetScale(const clap_plugin_t*, double) { return false; }

bool guiGetSize(const clap_plugin_t* p, uint32_t* width, uint32_t* height) {
  const UiSize s = self(p)->editor.size();
  *width = s.width;
  *height = s.height;
  return true;
}

bool guiCanResize(const clap_plugin_t*) { return true; }

bool guiGetResizeHints(const clap_plugin_t*, clap_gui_resize_hints_t* hints) {
  hints->can_resize_horizontally = true;
  hints->can_resize_vertically = true;
  hints->preserve_aspect_ratio = true;
  hints->aspect_ratio_width = kPanelWidth;
  hints->aspect_ratio_height = kPanelHeight;
  return true;
}

// Returns the nearest valid size; the editor always keeps 1040:720.
bool guiAdjustSize(const clap_plugin_t*, uint32_t* width, uint32_t* height) {
  const UiSize s = snapSize(*width, *height);
  *width = s.width;
  *height = s.height;
  return true;
}

bool guiSetSize(const clap_plugin_t* p, uint32_t width, uint32_t height) {
  self(p)->editor.resize(scaleForRequest(width, height));
  return true;
}

bool guiSetParent(const clap_plugin_t* p, const clap_window_t* window) {
  Plugin* s = self(p);
#ifdef SUITE_MACOS_COCOA
  const bool opened = s->editor.open(window->cocoa);
#elif defined(SUITE_WIN32)
  const bool opened = s->editor.open(
      window->win32 ? reinterpret_cast<void*>(window->win32) : nullptr);
#else
  const bool opened = s->editor.open(
      window->x11 ? reinterpret_cast<void*>(
                        static_cast<uintptr_t>(window->x11))
                  : nullptr);
#endif
  s->shared.editorOpen.store(opened, std::memory_order_release);
  return opened;
}

bool guiSetTransient(const clap_plugin_t*, const clap_window_t*) { return false; }

void guiSuggestTitle(const clap_plugin_t*, const char*) {}

bool guiShow(const clap_plugin_t*) { return true; }

bool guiHide(const clap_plugin_t*) { return true; }

const clap_plugin_gui_t kGuiExt = {
    guiIsApiSupported, guiGetPreferredApi, guiCreate, guiDestroy, guiSetScale,
    guiGetSize, guiCanResize, guiGetResizeHints, guiAdjustSize, guiSetSize,
    guiSetParent, guiSetTransient, guiSuggestTitle, guiShow, guiHide,
};

uint32_t latencyGet(const clap_plugin_t* p) {
  return static_cast<uint32_t>(self(p)->engine.latencySamples());
}

const clap_plugin_latency_t kLatencyExt = {latencyGet};

// --- Plugin lifecycle -------------------------------------------------------

bool pluginInit(const clap_plugin_t*) { return true; }

void pluginDestroy(const clap_plugin_t* p) {
  delete self(p);
}

bool pluginActivate(const clap_plugin_t* p, double sampleRate, uint32_t,
                    uint32_t) {
  Plugin* s = self(p);
  s->sampleRate = sampleRate;
  s->engine.prepare(static_cast<float>(sampleRate));
  s->irBank = pedal::loadIrBank(
      pedal::irDir(), static_cast<int>(std::lround(sampleRate)));
  s->namNames = pedal::listNamFiles(pedal::namDir());
  s->shared.namBankCount.store(
      static_cast<int>(s->namNames.size()), std::memory_order_relaxed);
  s->lastNamIndex = -2;
  s->shared.irBankCount.store(
      s->irBank ? static_cast<int>(s->irBank->entries.size()) : 0,
      std::memory_order_relaxed);
  s->irDirty = true;
  s->engine.setControls(controlsFrom(s->shared), s->shared.revision());
  for (int i = 0; i < kSlotCount; ++i) {
    s->reportedTypes[i] = static_cast<int>(
        s->shared.get(slotParam(i, kSlotOffsetType)) + 0.5);
  }
  s->active.store(true, std::memory_order_relaxed);
  // REAPER only picks up a new latency when the plugin calls changed(), so do
  // that here (being-activated is the one legal moment) - but only when the
  // value actually changed, so a host that reacts by restarting cannot loop.
  const uint32_t latencyNow = s->engine.latencySamples();
  s->latencyQueued.store(false, std::memory_order_relaxed);
  if (latencyNow != s->reportedLatency.exchange(latencyNow)) {
    if (s->host && s->host->get_extension) {
      const auto* latency = static_cast<const clap_host_latency_t*>(
          s->host->get_extension(s->host, CLAP_EXT_LATENCY));
      if (latency && latency->changed) {
        latency->changed(s->host);
      }
    }
  }
  return true;
}

void pluginDeactivate(const clap_plugin_t* p) {
  self(p)->active.store(false, std::memory_order_relaxed);
}

bool pluginStartProcessing(const clap_plugin_t*) { return true; }

void pluginStopProcessing(const clap_plugin_t*) {}

void pluginReset(const clap_plugin_t* p) {
  self(p)->engine.reset();
}

clap_process_status pluginProcess(const clap_plugin_t* p, const clap_process_t* proc) {
  Plugin* s = self(p);
  const uint32_t frames = proc->frames_count;
  // Hosts publish tempo through clap_process_t::transport.
  if (proc->transport) {
    const clap_event_transport_t* t = proc->transport;
    if ((t->flags & CLAP_TRANSPORT_HAS_TEMPO) && std::isfinite(t->tempo) &&
        t->tempo > 1.0) {
      s->engine.setTempo(static_cast<float>(t->tempo), true);
      s->shared.bpm.store(static_cast<float>(t->tempo),
                          std::memory_order_relaxed);
      s->shared.hostTempo.store(true, std::memory_order_relaxed);
    }
  }
  if (proc->in_events) {
    applyEvents(s, proc->in_events);
  }
  emitDirty(s, proc->out_events);

  if (proc->audio_inputs_count == 0 || proc->audio_outputs_count == 0) {
    return CLAP_PROCESS_CONTINUE;
  }
  // Be tolerant of mono or partially connected buffers.
  const clap_audio_buffer_t& inBuf = proc->audio_inputs[0];
  const clap_audio_buffer_t& outBuf = proc->audio_outputs[0];
  if (!outBuf.data32 || !inBuf.data32 || !outBuf.data32[0] || !inBuf.data32[0]) {
    return CLAP_PROCESS_CONTINUE;
  }
  float* left = outBuf.data32[0];
  float* right = nullptr;
  if (outBuf.channel_count > 1 && outBuf.data32[1]) {
    right = outBuf.data32[1];
  } else {
    if (s->monoRight.size() < frames) {
      s->monoRight.resize(frames);
    }
    right = s->monoRight.data();
  }
  const float* inL = inBuf.data32[0];
  const float* inR = inBuf.channel_count > 1 && inBuf.data32[1] ? inBuf.data32[1] : inL;
  if (left != inL) {
    std::memcpy(left, inL, frames * sizeof(float));
  }
  if (right != inR) {
    std::memcpy(right, inR, frames * sizeof(float));
  }

  if (proc->in_events) {
    const uint32_t count = proc->in_events->size(proc->in_events);
    for (uint32_t i = 0; i < count; ++i) {
      const auto* header = proc->in_events->get(proc->in_events, i);
      if (!header || header->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;

      // MIDI control is opt-in: a rack on a MIDI instrument track would
      // otherwise react to the instrument's own notes and CCs.  While it is
      // off, only the arm note is observed (it switches control on); every
      // other event is ignored.
      if (s->shared.get(P_MIDI_ENABLE) <= 0.5) {
        bool arm = false;
        if (header->type == CLAP_EVENT_NOTE_ON) {
          const auto* note = reinterpret_cast<const clap_event_note_t*>(header);
          arm = isMidiArmNote(note->key, note->velocity > 0.0 ? 1 : 0);
        } else if (header->type == CLAP_EVENT_MIDI) {
          const auto* midi = reinterpret_cast<const clap_event_midi_t*>(header);
          if ((midi->data[0] & 0xF0) == 0x90) {
            arm = isMidiArmNote(midi->data[1] & 0x7F, midi->data[2] & 0x7F);
          }
        }
        if (arm) {
          s->shared.set(P_MIDI_ENABLE, 1.0);
        }
        continue;
      }

      if (header->type == CLAP_EVENT_NOTE_ON) {
        const auto* note = reinterpret_cast<const clap_event_note_t*>(header);
        if (note->velocity <= 0.0) continue;
        const int learnSlot = s->shared.midiLearnSlot.load();
        if (learnSlot >= 0) {
          assignNoteMapping(s->shared, learnSlot, note->key);
          s->shared.midiLearnSlot.store(-1);
          s->shared.midiLearnSlotState.store(-1);
          continue;
        }
        const int slot = mappedNoteSlot(s->shared, note->key);
        if (slot >= 0) toggleSlotBypass(s->shared, slot);
      } else if (header->type == CLAP_EVENT_MIDI) {
        const auto* midi = reinterpret_cast<const clap_event_midi_t*>(header);
        const uint8_t status = midi->data[0] & 0xF0;
        if (status == 0xC0) {
          const int program = midi->data[1] & 0x7F;
          if (s->shared.editorOpen.load(std::memory_order_relaxed)) {
            s->shared.midiSetlistPcValue.store(program,
                                               std::memory_order_relaxed);
            s->shared.midiSetlistPcSeq.fetch_add(1, std::memory_order_release);
          } else {
            s->performanceProgram(program);
          }
          continue;
        }
        if (status == 0x90 && (midi->data[2] & 0x7F) > 0) {
          const int learnedNote = midi->data[1] & 0x7F;
          const int learnSlot = s->shared.midiLearnSlot.load();
          if (learnSlot >= 0) {
            assignNoteMapping(s->shared, learnSlot, learnedNote);
            s->shared.midiLearnSlot.store(-1);
            s->shared.midiLearnSlotState.store(-1);
            continue;
          }
          const int slot = mappedNoteSlot(s->shared, learnedNote);
          if (slot >= 0) toggleSlotBypass(s->shared, slot);
          continue;
        }
        if (status != 0xB0) continue;
        const int cc = midi->data[1] & 0x7F;
        const int learnSlot = s->shared.midiLearnSlot.load();
        if (learnSlot >= 0) {
          assignCcMapping(s->shared, learnSlot, cc);
          s->shared.midiLearnSlot.store(-1);
          s->shared.midiLearnSlotState.store(-1);
          continue;
        }
        if (s->shared.midiLearnExpr.exchange(false)) {
          s->shared.set(P_MIDI_EXPR_CC, static_cast<double>(cc));
          s->shared.set(P_MIDI_EXPR_ON, 1.0);
          s->shared.midiLearnExprState.store(false);
          continue;
        }
        if (expressionEnabled(s->shared) &&
            cc == expressionCc(s->shared)) {
          applyExpression(s->shared, (midi->data[2] & 0x7F) / 127.0f);
          continue;
        }
        if (cc == 11 || cc == 4) {
          applyExpression(s->shared, (midi->data[2] & 0x7F) / 127.0f);
          continue;
        }
        const bool now = (midi->data[2] & 0x7F) >= 64;
        if (cc == kSetlistPrevCc || cc == kSetlistNextCc ||
            cc == kBankPrevCc || cc == kBankNextCc) {
          const bool was = s->lastCc[cc] >= 64;
          s->lastCc[cc] = midi->data[2] & 0x7F;
          if (now && !was) {
            const bool uiOpen =
                s->shared.editorOpen.load(std::memory_order_relaxed);
            if (uiOpen) {
              if (cc == kSetlistPrevCc) {
                s->shared.midiSetlistPrevSeq.fetch_add(
                    1, std::memory_order_release);
              } else if (cc == kSetlistNextCc) {
                s->shared.midiSetlistNextSeq.fetch_add(
                    1, std::memory_order_release);
              } else if (cc == kBankPrevCc) {
                s->shared.midiBankPrevSeq.fetch_add(
                    1, std::memory_order_release);
              } else {
                s->shared.midiBankNextSeq.fetch_add(
                    1, std::memory_order_release);
              }
            } else {
              if (cc == kSetlistPrevCc) {
                s->performanceSetlistStep(-1);
              } else if (cc == kSetlistNextCc) {
                s->performanceSetlistStep(1);
              } else if (cc == kBankPrevCc) {
                s->performanceBankStep(-1);
              } else {
                s->performanceBankStep(1);
              }
            }
          }
          continue;
        }
        const bool was = s->lastCc[cc] >= 64;
        s->lastCc[cc] = midi->data[2] & 0x7F;
        if (now && !was) {
          const int slot = mappedCcSlot(s->shared, cc);
          if (slot >= 0) toggleSlotBypass(s->shared, slot);
        }
      }
    }
  }

  if (s->filesChanged.exchange(false, std::memory_order_acquire)) {
    s->irBank = pedal::loadIrBank(
        pedal::irDir(), static_cast<int>(std::lround(s->sampleRate)));
    s->namNames = pedal::listNamFiles(pedal::namDir());
    s->shared.irBankCount.store(
        s->irBank ? static_cast<int>(s->irBank->entries.size()) : 0,
        std::memory_order_relaxed);
    s->shared.namBankCount.store(static_cast<int>(s->namNames.size()),
                                 std::memory_order_relaxed);
    s->lastIrIndex = -2;
    s->lastNamIndex = -2;
  }

  s->engine.setControls(controlsFrom(s->shared), s->shared.revision());

  const int irIndex =
      static_cast<int>(std::lround(s->shared.get(P_CAB_IR)));
  if (irIndex != s->lastIrIndex || s->irDirty) {
    s->lastIrIndex = irIndex;
    s->irDirty = false;
    const pedal::IrEntry* entry = nullptr;
    if (s->irBank && irIndex > 0 &&
        irIndex <= static_cast<int>(s->irBank->entries.size())) {
      entry = &s->irBank->entries[static_cast<size_t>(irIndex - 1)];
    }
    if (entry && !entry->h.empty()) {
      s->engine.setCabIr(entry->h.data(), static_cast<int>(entry->h.size()));
    } else {
      s->engine.setCabIr(nullptr, 0);
    }
  }

  const int namIndex =
      static_cast<int>(std::lround(s->shared.get(P_NAM_MODEL)));
  if (namIndex != s->lastNamIndex) {
    s->lastNamIndex = namIndex;
    std::string namPath;
    if (namIndex > 0 &&
        namIndex <= static_cast<int>(s->namNames.size())) {
      namPath = pedal::namDir() + "/" +
                s->namNames[static_cast<size_t>(namIndex - 1)];
    }
    s->engine.setNamModel(namPath);
  }

  const uint32_t latencyNow = static_cast<uint32_t>(s->engine.latencySamples());
  if (latencyNow != s->reportedLatency.load(std::memory_order_relaxed) &&
      !s->latencyQueued.exchange(true) && s->host &&
      s->host->request_callback) {
    s->host->request_callback(s->host);
  }

  bool typesChanged = false;
  for (int i = 0; i < kSlotCount; ++i) {
    const int type = static_cast<int>(
        s->shared.get(slotParam(i, kSlotOffsetType)) + 0.5);
    if (type != s->reportedTypes[i]) {
      s->reportedTypes[i] = type;
      typesChanged = true;
    }
  }
  if (typesChanged && s->host && s->host->request_callback &&
      !s->rescanQueued.exchange(true)) {
    s->host->request_callback(s->host);
  }

  s->engine.process(left, right, static_cast<int>(frames), s->meters);
  s->shared.tunerHz.store(s->engine.tuner().frequency(),
                          std::memory_order_relaxed);
  s->shared.tunerCents.store(s->engine.tuner().cents(),
                             std::memory_order_relaxed);
  s->shared.tunerConfidence.store(s->engine.tuner().confidence(),
                                  std::memory_order_relaxed);
  s->shared.tunerNote.store(s->engine.tuner().midiNote(),
                            std::memory_order_relaxed);
  emitGr(s, proc->out_events);

  s->shared.bpm.store(s->meters.bpm, std::memory_order_relaxed);
  s->shared.hostTempo.store(s->meters.hostTempo, std::memory_order_relaxed);
  s->shared.inPeakDb.store(s->meters.inPeakDb, std::memory_order_relaxed);
  s->shared.outPeakDb.store(s->meters.outPeakDb, std::memory_order_relaxed);
  s->shared.inPeakLDb.store(s->meters.inPeakLDb, std::memory_order_relaxed);
  s->shared.inPeakRDb.store(s->meters.inPeakRDb, std::memory_order_relaxed);
  s->shared.outPeakLDb.store(s->meters.outPeakLDb, std::memory_order_relaxed);
  s->shared.outPeakRDb.store(s->meters.outPeakRDb, std::memory_order_relaxed);
  for (int i = 0; i < kSlotCount; ++i)
    s->shared.slotGrDb[i].store(s->meters.slotGrDb[i],
                                std::memory_order_relaxed);
  return CLAP_PROCESS_CONTINUE;
}

double gainAdjustmentGet(const clap_plugin_t* p) {
  const Plugin* s = self(p);
  double gr = 0.0;
  for (int i = 0; i < kSlotCount; ++i) {
    gr = std::max(gr, static_cast<double>(s->meters.slotGrDb[i]));
  }
  return -gr;
}

const clap_plugin_gain_adjustment_metering_t kGainAdjustmentMeteringExt = {
    gainAdjustmentGet,
};

const void* pluginGetExtension(const clap_plugin_t*, const char* id) {
  if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) {
    return &kParamsExt;
  }
  if (std::strcmp(id, CLAP_EXT_STATE) == 0) {
    return &kStateExt;
  }
  if (std::strcmp(id, CLAP_EXT_NOTE_PORTS) == 0) {
    return &kNotePortsExt;
  }
  if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) {
    return &kAudioPortsExt;
  }
  if (std::strcmp(id, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS) == 0) {
    return &kConfigurablePortsExt;
  }
  if (std::strcmp(id, CLAP_EXT_GUI) == 0) {
    return &kGuiExt;
  }
  if (std::strcmp(id, CLAP_EXT_LATENCY) == 0) {
    return &kLatencyExt;
  }
  if (std::strcmp(id, CLAP_EXT_GAIN_ADJUSTMENT_METERING) == 0) {
    return &kGainAdjustmentMeteringExt;
  }
  return nullptr;
}

void pluginOnMainThread(const clap_plugin_t* p) {
  Plugin* s = self(p);
  if (s->latencyQueued.exchange(false)) {
    if (s->host && s->host->get_extension) {
      const auto* latency = static_cast<const clap_host_latency_t*>(
          s->host->get_extension(s->host, CLAP_EXT_LATENCY));
      if (latency && latency->changed) latency->changed(s->host);
    }
    s->reportedLatency.store(
        static_cast<uint32_t>(s->engine.latencySamples()),
        std::memory_order_relaxed);
  }
  if (!s->rescanQueued.exchange(false)) return;
  if (!s->host || !s->host->get_extension) return;
  const auto* params = static_cast<const clap_host_params_t*>(
      s->host->get_extension(s->host, CLAP_EXT_PARAMS));
  if (params && params->rescan) {
    params->rescan(s->host, CLAP_PARAM_RESCAN_ALL);
  }
}

// Copies a dropped file into one of the user folders.  Returns false if the
// file could not be copied.
bool copyDroppedFile(const std::string& src, const std::string& dir) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const auto name = std::filesystem::path(src).filename();
  if (name.empty()) return false;
  std::filesystem::copy_file(src, std::filesystem::path(dir) / name,
                             std::filesystem::copy_options::overwrite_existing,
                             ec);
  return !ec;
}

// Main thread: a .nam capture or a .wav IR dropped on the editor.  The banks
// are owned by the audio thread, so this only marks them for reload.
void importDroppedFiles(Plugin* s, const std::vector<std::string>& paths) {
  bool changed = false;
  for (const auto& path : paths) {
    std::string ext = std::filesystem::path(path).extension().string();
    for (char& c : ext) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (ext == ".nam") {
      changed = copyDroppedFile(path, pedal::namDir()) || changed;
    } else if (ext == ".wav") {
      changed = copyDroppedFile(path, pedal::irDir()) || changed;
    }
  }
  if (!changed) return;
  s->filesChanged.store(true, std::memory_order_release);
  if (s->host && s->host->request_process) {
    s->host->request_process(s->host);
  }
}

Plugin* createPlugin(const clap_host_t* host) {
  Plugin* s = new Plugin();
  s->host = host;
  s->plugin.desc = &kDescriptor;
  s->plugin.plugin_data = s;
  s->plugin.init = pluginInit;
  s->plugin.destroy = pluginDestroy;
  s->plugin.activate = pluginActivate;
  s->plugin.deactivate = pluginDeactivate;
  s->plugin.start_processing = pluginStartProcessing;
  s->plugin.stop_processing = pluginStopProcessing;
  s->plugin.reset = pluginReset;
  s->plugin.process = pluginProcess;
  s->plugin.get_extension = pluginGetExtension;
  s->plugin.on_main_thread = pluginOnMainThread;
  s->engine.prepare(48000.0f);
  pedal::ensureUserDirs();
  initializeRack(s->shared);
  s->reloadPerformance();
  s->irBank = pedal::loadIrBank(pedal::irDir(), 48000);
  s->namNames = pedal::listNamFiles(pedal::namDir());
  s->shared.namBankCount.store(
      static_cast<int>(s->namNames.size()), std::memory_order_relaxed);
  s->shared.irBankCount.store(
      s->irBank ? static_cast<int>(s->irBank->entries.size()) : 0,
      std::memory_order_relaxed);
  // Latency may only change while the plugin is being activated, so the
  // oversampling switch is applied on the host's restart, not mid-block.
  s->editor.requestFlush = [s] {
    if (s->host && s->host->request_process) {
      s->host->request_process(s->host);
    }
  };
  s->editor.onFilesDropped = [s](const std::vector<std::string>& paths) {
    importDroppedFiles(s, paths);
  };
  return s;
}

// --- Factory and entry ------------------------------------------------------

uint32_t factoryCount(const clap_plugin_factory_t*) { return 1; }

const clap_plugin_descriptor_t* factoryDescriptor(const clap_plugin_factory_t*, uint32_t index) {
  return index == 0 ? &kDescriptor : nullptr;
}

const clap_plugin_t* factoryCreate(const clap_plugin_factory_t*, const clap_host_t* host,
                                   const char* id) {
  if (std::strcmp(id, kPluginId) != 0) {
    return nullptr;
  }
  return &createPlugin(host)->plugin;
}

const clap_plugin_factory_t kFactory = {factoryCount, factoryDescriptor, factoryCreate};

bool entryInit(const char*) {
  // Do not call XInitThreads() here: the host has already used Xlib by the
  // time plugins are loaded, and initialising threading afterwards is
  // undefined behaviour (it stopped the editor loading in REAPER).  The
  // editor instead confines every Xlib call to its own thread.
  return true;
}

void entryDeinit() {}

const void* entryGetFactory(const char* factoryId) {
  return std::strcmp(factoryId, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kFactory : nullptr;
}

} // namespace
} // namespace pedal

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION,
    pedal::entryInit,
    pedal::entryDeinit,
    pedal::entryGetFactory,
};
