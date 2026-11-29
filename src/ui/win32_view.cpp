// Pedal Suite - Win32 view host
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Draws the cairo Panel into a child HWND and forwards mouse, wheel, keyboard
// and drag-and-drop events.  The host gives us a parent HWND through the CLAP
// gui extension; the panel keeps its 1040x720 logical coordinates and this
// view centres and scales it into whatever size the host asks for.

#include "ui/win32_view.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include <cairo.h>
#include <cairo-win32.h>

#include "ui/panel.hpp"

using namespace pedal;

namespace {

constexpr UINT_PTR kTimerId = 1;
constexpr UINT kTickMs = 33;
constexpr wchar_t kWindowClass[] = L"PedalSuiteView";

struct ViewState {
  Panel* panel = nullptr;
  Shared* shared = nullptr;
  PanelState* state = nullptr;
  std::function<void(const std::vector<std::string>&)> onFilesDropped;
};

struct Placement {
  double scale = 1.0;
  double offsetX = 0.0;
  double offsetY = 0.0;
};

Placement placementFor(int width, int height) {
  Placement p;
  p.scale = std::min(width / static_cast<double>(kPanelWidth),
                     height / static_cast<double>(kPanelHeight));
  if (!(p.scale > 0.0)) p.scale = 1.0;
  p.offsetX = (width - kPanelWidth * p.scale) * 0.5;
  p.offsetY = (height - kPanelHeight * p.scale) * 0.5;
  return p;
}

std::string toUtf8(const std::wstring& wide) {
  if (wide.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                                       static_cast<int>(wide.size()), nullptr,
                                       0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string out(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                      static_cast<int>(wide.size()), out.data(), size, nullptr,
                      nullptr);
  return out;
}

struct ViewImpl {
  HWND hwnd = nullptr;
  ViewState state;
  cairo_surface_t* surface = nullptr;
  cairo_t* context = nullptr;
  int surfaceWidth = 0;
  int surfaceHeight = 0;
  int width = kPanelWidth;
  int height = kPanelHeight;
  bool dragging = false;

  void destroySurface() {
    if (context) {
      cairo_destroy(context);
      context = nullptr;
    }
    if (surface) {
      cairo_surface_destroy(surface);
      surface = nullptr;
    }
    surfaceWidth = surfaceHeight = 0;
  }

  bool rebuild(int w, int h) {
    destroySurface();
    surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
      cairo_surface_destroy(surface);
      surface = nullptr;
      return false;
    }
    context = cairo_create(surface);
    surfaceWidth = w;
    surfaceHeight = h;
    return true;
  }

  Placement placement() const {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    return placementFor(rc.right - rc.left, rc.bottom - rc.top);
  }

  void paint(HDC hdc) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w < 1 || h < 1) return;

    if (!state.panel || !state.shared || !state.state) {
      RECT fill{0, 0, w, h};
      HBRUSH brush = CreateSolidBrush(RGB(18, 18, 18));
      if (brush) {
        FillRect(hdc, &fill, brush);
        DeleteObject(brush);
      }
      return;
    }

    if (!surface || surfaceWidth != w || surfaceHeight != h) {
      if (!rebuild(w, h)) return;
    }
    const Placement place = placementFor(w, h);
    cairo_set_source_rgb(context, 0.07, 0.07, 0.07);
    cairo_paint(context);
    cairo_save(context);
    cairo_translate(context, place.offsetX, place.offsetY);
    cairo_scale(context, place.scale, place.scale);
    state.panel->draw(context, *state.shared, *state.state);
    cairo_restore(context);
    cairo_surface_flush(surface);

    cairo_surface_t* windowSurface = cairo_win32_surface_create(hdc);
    if (cairo_surface_status(windowSurface) == CAIRO_STATUS_SUCCESS) {
      cairo_t* cr = cairo_create(windowSurface);
      cairo_set_source_surface(cr, surface, 0.0, 0.0);
      cairo_paint(cr);
      cairo_destroy(cr);
      cairo_surface_flush(windowSurface);
    }
    cairo_surface_destroy(windowSurface);
  }

  void tick() {
    if (state.panel && state.shared && state.state) {
      state.panel->tick(*state.shared, *state.state);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
  }

  void logicalPoint(LPARAM lp, double* x, double* y) const {
    const Placement place = placement();
    *x = (GET_X_LPARAM(lp) - place.offsetX) / place.scale;
    *y = (GET_Y_LPARAM(lp) - place.offsetY) / place.scale;
  }

  bool fine() const { return (GetKeyState(VK_SHIFT) & 0x8000) != 0; }

  void drop(HDROP drop) {
    std::vector<std::string> paths;
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
      const UINT length = DragQueryFileW(drop, i, nullptr, 0);
      if (length == 0) continue;
      std::wstring wide(static_cast<size_t>(length) + 1, L'\0');
      if (DragQueryFileW(drop, i, wide.data(), length + 1) == 0) continue;
      wide.resize(length);
      paths.push_back(toUtf8(wide));
    }
    DragFinish(drop);
    if (state.onFilesDropped && !paths.empty()) {
      state.onFilesDropped(paths);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
  }
};

LRESULT CALLBACK viewProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  ViewImpl* impl = reinterpret_cast<ViewImpl*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE) {
    auto* create = reinterpret_cast<CREATESTRUCTW*>(lp);
    impl = static_cast<ViewImpl*>(create->lpCreateParams);
    if (impl) impl->hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(impl));
  }
  if (!impl) {
    return DefWindowProcW(hwnd, msg, wp, lp);
  }

  switch (msg) {
    case WM_TIMER:
      if (wp == kTimerId) {
        impl->tick();
        return 0;
      }
      break;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      impl->paint(hdc);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_SIZE:
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    case WM_MOUSEMOVE:
      if (impl->state.panel) {
        double x = 0.0, y = 0.0;
        impl->logicalPoint(lp, &x, &y);
        impl->state.panel->pointerMove(*impl->state.shared, *impl->state.state,
                                       x, y, impl->fine());
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_LBUTTONDOWN:
      if (impl->state.panel) {
        SetFocus(hwnd);
        SetCapture(hwnd);
        impl->dragging = true;
        double x = 0.0, y = 0.0;
        impl->logicalPoint(lp, &x, &y);
        impl->state.panel->pointerDown(*impl->state.shared, *impl->state.state,
                                       x, y, impl->fine());
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_LBUTTONUP:
      if (impl->state.panel) {
        if (impl->dragging) ReleaseCapture();
        impl->dragging = false;
        impl->state.panel->pointerUp(*impl->state.shared, *impl->state.state);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_RBUTTONDOWN:
      if (impl->state.panel) {
        SetFocus(hwnd);
        double x = 0.0, y = 0.0;
        impl->logicalPoint(lp, &x, &y);
        impl->state.panel->beginTextEntry(*impl->state.shared,
                                          *impl->state.state, x, y);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_MOUSEWHEEL: {
      if (impl->state.panel) {
        POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &point);
        const Placement place = impl->placement();
        const double x = (point.x - place.offsetX) / place.scale;
        const double y = (point.y - place.offsetY) / place.scale;
        const double steps =
            static_cast<double>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
        impl->state.panel->wheel(*impl->state.shared, *impl->state.state, x, y,
                                 steps);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_KEYDOWN:
      if (impl->state.panel) {
        switch (wp) {
          case VK_RETURN:
            impl->state.panel->textKey(*impl->state.shared, *impl->state.state,
                                       Panel::kTextEnter, 0);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          case VK_ESCAPE:
            impl->state.panel->textKey(*impl->state.shared, *impl->state.state,
                                       Panel::kTextEscape, 0);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          case VK_BACK:
            impl->state.panel->textKey(*impl->state.shared, *impl->state.state,
                                       Panel::kTextBackspace, 0);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          default:
            break;
        }
      }
      break;
    case WM_CHAR: {
      if (impl->state.panel) {
        const wchar_t ch = static_cast<wchar_t>(wp);
        if (ch == L'\r' || ch == L'\n' || ch == L'\b' || ch == 27) {
          return 0;
        }
        if (ch < 32 && ch != L'\t') return 0;
        std::wstring one(1, ch);
        const std::string utf8 = toUtf8(one);
        for (const char byte : utf8) {
          impl->state.panel->textKey(*impl->state.shared, *impl->state.state, 0,
                                     byte);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_DROPFILES:
      impl->drop(reinterpret_cast<HDROP>(wp));
      return 0;
    case WM_CAPTURECHANGED:
      impl->dragging = false;
      return 0;
    case WM_SETCURSOR:
      SetCursor(LoadCursorW(nullptr, IDC_ARROW));
      return TRUE;
    case WM_NCDESTROY:
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void registerWindowClass() {
  static bool registered = false;
  if (registered) return;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = viewProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kWindowClass;
  RegisterClassExW(&wc);
  registered = true;
}

} // namespace

namespace pedal {

struct Win32View::Impl {
  ViewImpl view;
};

Win32View::Win32View() : impl_(std::make_unique<Impl>()) {}

Win32View::~Win32View() { detach(); }

void Win32View::setContent(Panel* panel, Shared* shared, PanelState* state) {
  impl_->view.state.panel = panel;
  impl_->view.state.shared = shared;
  impl_->view.state.state = state;
  impl_->view.state.onFilesDropped = onFilesDropped;
}

void Win32View::attach(void* parentHwnd) {
  HWND parent = static_cast<HWND>(parentHwnd);
  if (!parent) return;
  ViewImpl& view = impl_->view;

  if (!view.hwnd) {
    registerWindowClass();
    view.hwnd = CreateWindowExW(
        0, kWindowClass, L"Pedal Suite",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0,
        view.width, view.height, parent, nullptr, GetModuleHandleW(nullptr),
        &view);
    if (!view.hwnd) return;
    SetTimer(view.hwnd, kTimerId, kTickMs, nullptr);
    DragAcceptFiles(view.hwnd, TRUE);
  } else {
    SetParent(view.hwnd, parent);
    ShowWindow(view.hwnd, SW_SHOW);
  }
  SetWindowPos(view.hwnd, nullptr, 0, 0, view.width, view.height,
               SWP_NOZORDER | SWP_NOACTIVATE);
  InvalidateRect(view.hwnd, nullptr, FALSE);
}

void Win32View::detach() {
  ViewImpl& view = impl_->view;
  if (!view.hwnd) return;
  KillTimer(view.hwnd, kTimerId);
  DestroyWindow(view.hwnd);
  view.hwnd = nullptr;
  view.destroySurface();
}

void Win32View::resize(int width, int height) {
  ViewImpl& view = impl_->view;
  view.width = std::max(1, width);
  view.height = std::max(1, height);
  if (view.hwnd) {
    SetWindowPos(view.hwnd, nullptr, 0, 0, view.width, view.height,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
    InvalidateRect(view.hwnd, nullptr, FALSE);
  }
}

} // namespace pedal
