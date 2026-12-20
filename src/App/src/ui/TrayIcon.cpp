#include <pch.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <shlwapi.h>
#include <ui/TrayIcon.hpp>
#include <core/StringResources.hpp>
#include <util/Util.hpp>
#include <resource.h>

#include <array>
#include <type_traits>

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Helpers ///////////////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

static Gdiplus::Color GetSystemBrushColor(const wchar_t* resourceKey) {
    try {
        auto resources = winrt::Microsoft::UI::Xaml::Application::Current().Resources();
        auto obj = resources.Lookup(winrt::box_value(resourceKey));
        auto brush = obj.as<winrt::Microsoft::UI::Xaml::Media::SolidColorBrush>();
        auto c = brush.Color();
        return Gdiplus::Color(c.A, c.R, c.G, c.B);
    } catch (...) {
        return Gdiplus::Color(128, 128, 128);
    }
}

static Gdiplus::Color BlendColor(Gdiplus::Color from, Gdiplus::Color to, float amount) {
    amount = std::clamp(amount, 0.0f, 1.0f);
    auto lerp = [amount](BYTE a, BYTE b) {
        const auto value = static_cast<float>(a) + (static_cast<float>(b) - a) * amount;
        return static_cast<BYTE>(std::clamp(static_cast<int>(value + 0.5f), 0, 255));
    };
    return Gdiplus::Color(lerp(from.GetA(), to.GetA()),
                          lerp(from.GetR(), to.GetR()),
                          lerp(from.GetG(), to.GetG()),
                          lerp(from.GetB(), to.GetB()));
}

static HICON CreateHIconFromBitmap(Gdiplus::Bitmap& bitmap) {
    int w = bitmap.GetWidth();
    int h = bitmap.GetHeight();
    if (w <= 0 || h <= 0) return nullptr;

    // Use BITMAPV5HEADER with explicit alpha mask so CreateIconIndirect
    // preserves per-pixel alpha. A black 1bpp mask tells Windows to use
    // the alpha channel from the 32bpp color bitmap instead of the mask.
    BITMAPV5HEADER bi = {};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = w;
    bi.bV5Height = -h; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC hdc = GetDC(nullptr);
    if (!hdc) return nullptr;
    auto cleanupHdc = wil::scope_exit([hdc]() { ReleaseDC(nullptr, hdc); });

    void* dibBits = nullptr;
    HBITMAP hbmColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!hbmColor || !dibBits) return nullptr;
    wil::unique_hbitmap ubmColor(hbmColor);

    // Monochrome mask: all black (0) -> Windows uses alpha from color bitmap
    HBITMAP hbmMask = CreateBitmap(w, h, 1, 1, nullptr);
    if (!hbmMask) return nullptr;
    wil::unique_hbitmap ubmMask(hbmMask);

    // Fill mask with black
    wil::unique_hdc maskDC(CreateCompatibleDC(hdc));
    if (!maskDC) return nullptr;
    HBITMAP oldMask = static_cast<HBITMAP>(SelectObject(maskDC.get(), ubmMask.get()));
    auto cleanupMask = wil::scope_exit([&]() { SelectObject(maskDC.get(), oldMask); });
    THROW_LAST_ERROR_IF(!PatBlt(maskDC.get(), 0, 0, w, h, BLACKNESS));

    // Copy ARGB pixels from GDI+ bitmap.
    // GDI+ may expose a stride that does not match width*4, so copy row-by-row.
    Gdiplus::Rect rect(0, 0, w, h);
    Gdiplus::BitmapData bitmapData;
    Gdiplus::Status status = bitmap.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &bitmapData);
    if (status != Gdiplus::Ok) return nullptr;
    auto cleanupBits = wil::scope_exit([&]() { bitmap.UnlockBits(&bitmapData); });

    if (!bitmapData.Scan0) return nullptr;
    const int sourceStride = bitmapData.Stride;
    if (sourceStride == 0) return nullptr;

    const size_t rowBytes = static_cast<size_t>(w) * 4;
    const auto srcBase = static_cast<std::byte const*>(bitmapData.Scan0);
    auto dstBase = static_cast<std::byte*>(dibBits);

    if (sourceStride > 0) {
        if (static_cast<size_t>(sourceStride) < rowBytes) return nullptr;
        for (int y = 0; y < h; ++y) {
            auto const* srcRow = srcBase + static_cast<size_t>(y) * static_cast<size_t>(sourceStride);
            auto* dstRow = dstBase + static_cast<size_t>(y) * rowBytes;
            memcpy(dstRow, srcRow, rowBytes);
        }
    } else {
        const size_t strideAbs = static_cast<size_t>(-sourceStride);
        if (strideAbs < rowBytes) return nullptr;
        for (int y = 0; y < h; ++y) {
            auto const* srcRow = srcBase + static_cast<size_t>(h - 1 - y) * strideAbs;
            auto* dstRow = dstBase + static_cast<size_t>(y) * rowBytes;
            memcpy(dstRow, srcRow, rowBytes);
        }
    }

    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmMask = ubmMask.get();
    ii.hbmColor = ubmColor.get();

    return CreateIconIndirect(&ii);
}

std::wstring_view TrayIconStateToString(TrayIconState state) noexcept {
    switch (state) {
        case TrayIconState::Idle: return L"Idle";
        case TrayIconState::Connecting: return L"Connecting";
        case TrayIconState::Connected: return L"Connected";
        case TrayIconState::Warning: return L"Warning";
        case TrayIconState::Error: return L"Error";
    }
    return L"Unknown";
}

static std::unique_ptr<Gdiplus::Bitmap> LoadBitmapResource(HINSTANCE hInst, int resId) {
    HRSRC hRes = FindResourceW(hInst, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hRes) return nullptr;

    HGLOBAL hData = LoadResource(hInst, hRes);
    if (!hData) return nullptr;

    DWORD size = SizeofResource(hInst, hRes);
    void* pData = LockResource(hData);
    if (!pData || size == 0) return nullptr;

    winrt::com_ptr<IStream> stream;
    stream.attach(SHCreateMemStream(static_cast<const BYTE*>(pData), size));
    if (!stream) return nullptr;

    auto bitmap = std::unique_ptr<Gdiplus::Bitmap>(Gdiplus::Bitmap::FromStream(stream.get()));
    if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok) return nullptr;
    return bitmap;
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Public Interface //////////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void TrayIcon::Initialize(HWND hwnd, UINT callbackMessage) {
    m_hwnd = hwnd;
    m_callbackMsg = callbackMessage;
    m_guid = c_trayGuid;

    CreateAllIcons();

    m_nid.cbSize = sizeof(m_nid);
    m_nid.hWnd = hwnd;
    m_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_GUID;
    m_nid.uCallbackMessage = callbackMessage;
    m_nid.uVersion = NOTIFYICON_VERSION_4;
    m_nid.hIcon = m_hIdle[GetBestIconSizeIndex()].get();
    m_nid.guidItem = m_guid;

    m_niid.cbSize = sizeof(m_niid);
    m_niid.hWnd = hwnd;
    m_niid.uID = 0;
    m_niid.guidItem = m_guid;
    m_initialized = true;
    m_iconDirty = true;
    m_tooltipDirty = true;

    SetLastError(ERROR_SUCCESS);
    if (!Shell_NotifyIconW(NIM_ADD, &m_nid)) {
        m_log.Trace(L"[TrayIcon] ERROR: Shell_NotifyIconW(NIM_ADD) failed lastError={0}", GetLastError());
        return;
    }
    SetLastError(ERROR_SUCCESS);
    const BOOL versionSet = Shell_NotifyIconW(NIM_SETVERSION, &m_nid);
    m_log.Trace(
        L"[TrayIcon] Shell_NotifyIconW(NIM_SETVERSION) ok={0} lastError={1}", versionSet != FALSE, GetLastError());
    m_registered = true;
    m_iconDirty = false;
    m_tooltipDirty = false;
    m_log.Trace(L"[TrayIcon] Initialized state={0} registered={1}", TrayIconStateToString(m_state), m_registered);
}

TrayIconState TrayIcon::State() const {
    return m_state;
}

void TrayIcon::SetState(TrayIconState state) {
    const auto previous = m_state;
    const bool changed = previous != state;
    if (!changed && !m_iconDirty) return;
    if (changed && state == TrayIconState::Connecting) m_connectingFrame = 0;
    m_state = state;
    m_iconDirty = true;
    m_log.Trace(L"[TrayIcon] SetState previous={0} requested={1} changed={2} initialized={3} registered={4}",
                TrayIconStateToString(previous),
                TrayIconStateToString(state),
                changed,
                m_initialized,
                m_registered);
    static_cast<void>(RefreshIcon(false, true));
}

void TrayIcon::SetTooltip(std::wstring_view text) {
    std::wstring tmp(text);
    if (!m_initialized) return;

    std::array<wchar_t, std::extent_v<decltype(NOTIFYICONDATAW::szTip)>> desired{};
    wcsncpy_s(desired.data(), desired.size(), tmp.c_str(), _TRUNCATE);
    if (std::ranges::equal(desired, m_nid.szTip) && !m_tooltipDirty) return;

    std::ranges::copy(desired, m_nid.szTip);
    m_tooltipDirty = true;
}

void TrayIcon::UpdateTheme() {
    CreateAllIcons();
    m_log.Trace(L"[TrayIcon] UpdateTheme refreshing state={0}", TrayIconStateToString(State()));
    static_cast<void>(RefreshIcon(true, true));
}

bool TrayIcon::AdvanceConnectingFrame() {
    if (m_state != TrayIconState::Connecting) return true;
    m_connectingFrame = static_cast<uint8_t>((m_connectingFrame + 1) % CONNECTING_FRAME_COUNT);
    m_iconDirty = true;
    return RefreshIcon(true, false);
}

std::optional<RECT> TrayIcon::GetIconRect() const {
    RECT rc{};
    auto hr = Shell_NotifyIconGetRect(&m_niid, &rc);
    if (FAILED(hr)) {
        m_log.Trace(L"[TrayIcon] ERROR: Shell_NotifyIconGetRect failed hr=0x{0:08X}", static_cast<uint32_t>(hr));
        return std::nullopt;
    }
    m_log.Trace(L"[TrayIcon] GetIconRect left={0} top={1} right={2} bottom={3}", rc.left, rc.top, rc.right, rc.bottom);
    return rc;
}

void TrayIcon::Reregister() {
    if (!m_initialized) return;
    SetLastError(ERROR_SUCCESS);
    if (!Shell_NotifyIconW(NIM_ADD, &m_nid)) {
        m_registered = false;
        m_iconDirty = true;
        m_tooltipDirty = true;
        m_log.Trace(L"[TrayIcon] ERROR: Shell_NotifyIconW(NIM_ADD) failed during reregister lastError={0}",
                    GetLastError());
        return;
    }
    SetLastError(ERROR_SUCCESS);
    const BOOL versionSet = Shell_NotifyIconW(NIM_SETVERSION, &m_nid);
    m_log.Trace(L"[TrayIcon] Reregister NIM_SETVERSION ok={0} lastError={1}", versionSet != FALSE, GetLastError());
    m_registered = true;
    m_iconDirty = false;
    m_tooltipDirty = false;
    m_log.Trace(L"[TrayIcon] Reregistered state={0}", TrayIconStateToString(m_state));
}

void TrayIcon::Remove() {
    if (!m_initialized) return;
    if (m_registered) {
        SetLastError(ERROR_SUCCESS);
        const BOOL deleted = Shell_NotifyIconW(NIM_DELETE, &m_nid);
        m_log.Trace(L"[TrayIcon] Shell_NotifyIconW(NIM_DELETE) ok={0} lastError={1}", deleted != FALSE, GetLastError());
    }
    m_registered = false;
    m_initialized = false;
    m_iconDirty = true;
    m_tooltipDirty = true;
}

/*------------------------------------------------------------------------------------------------------------*/
/*//////// Private Implementation ////////////////////////////////////////////////////////////////////////////*/
/*------------------------------------------------------------------------------------------------------------*/

void TrayIcon::CreateAllIcons() {
    auto baseImage = LoadBitmapResource(GetModuleHandleW(nullptr), IDB_TRAY_ICON);
    if (!baseImage) {
        m_log.Trace(L"[TrayIcon] ERROR: LoadBitmapResource failed");
        return;
    }

    auto base = GetSystemBrushColor(L"TextFillColorPrimaryBrush");
    auto success = GetSystemBrushColor(L"SystemFillColorSuccessBrush");
    auto critical = GetSystemBrushColor(L"SystemFillColorCriticalBrush");
    auto caution = GetSystemBrushColor(L"SystemFillColorCautionBrush");
    auto cautionBackground = GetSystemBrushColor(L"SystemFillColorCautionBackgroundBrush");

    decltype(m_hIdle) idle{};
    decltype(m_hConnected) connected{};
    decltype(m_hWarning) warning{};
    decltype(m_hError) error{};
    decltype(m_hConnecting) connecting{};
    constexpr std::array<float, CONNECTING_FRAME_COUNT> connectingPulse{
        0.10f, 0.4f, 0.7f, 1.0f, 1.0f, 0.7f, 0.4f, 0.10f};

    for (int i = 0; i < SIZE_COUNT; ++i) {
        int size = SIZES[i];
        try {
            idle[i] = CreateIconFromImage(*baseImage, size, base);
            connected[i] = CreateIconFromImage(*baseImage, size, success);
            // The full caution color, the brightest frame of the restart pulse, held steady.
            warning[i] = CreateIconFromImage(*baseImage, size, caution);
            error[i] = CreateIconFromImage(*baseImage, size, critical);
            for (int frame = 0; frame < CONNECTING_FRAME_COUNT; ++frame) {
                connecting[frame][i] = CreateIconFromImage(
                    *baseImage, size, BlendColor(cautionBackground, caution, connectingPulse[frame]));
            }
        } catch (...) {
            idle[i].reset();
            connected[i].reset();
            warning[i].reset();
            error[i].reset();
            for (int frame = 0; frame < CONNECTING_FRAME_COUNT; ++frame) {
                connecting[frame][i].reset();
            }
        }
    }
    for (int i = 0; i < SIZE_COUNT; ++i) {
        m_hIdle[i] = std::move(idle[i]);
        m_hConnected[i] = std::move(connected[i]);
        m_hWarning[i] = std::move(warning[i]);
        m_hError[i] = std::move(error[i]);
        for (int frame = 0; frame < CONNECTING_FRAME_COUNT; ++frame) {
            m_hConnecting[frame][i] = std::move(connecting[frame][i]);
        }
    }
    m_iconDirty = true;
}

int TrayIcon::GetBestIconSizeIndex() {
    int targetSize = GetSystemMetrics(SM_CXSMICON);
    if (targetSize == 0) targetSize = 16;

    for (int i = 0; i < SIZE_COUNT; ++i) {
        if (SIZES[i] >= targetSize) {
            return i;
        }
    }
    return SIZE_COUNT - 1;
}

bool TrayIcon::RefreshIcon(bool applyShell, bool logSuccess) {
    int sizeIdx = GetBestIconSizeIndex();
    TrayIconState state;
    uint8_t connectingFrame;
    if (!m_initialized) {
        m_log.Trace(L"[TrayIcon] RefreshIcon skipped; not initialized");
        return false;
    }
    state = m_state;
    connectingFrame = m_connectingFrame;
    HICON hIcon = nullptr;
    switch (state) {
        case TrayIconState::Idle: hIcon = m_hIdle[sizeIdx].get(); break;
        case TrayIconState::Connected: hIcon = m_hConnected[sizeIdx].get(); break;
        case TrayIconState::Warning: hIcon = m_hWarning[sizeIdx].get(); break;
        case TrayIconState::Error: hIcon = m_hError[sizeIdx].get(); break;
        case TrayIconState::Connecting:
            hIcon = m_hConnecting[connectingFrame % CONNECTING_FRAME_COUNT][sizeIdx].get();
            break;
    }
    m_nid.hIcon = hIcon;
    m_iconDirty = true;
    if (!applyShell) return true;
    if (m_registered) {
        SetLastError(ERROR_SUCCESS);
        const BOOL modified = Shell_NotifyIconW(NIM_MODIFY, &m_nid);
        const auto lastError = GetLastError();
        if (!modified) {
            m_log.Trace(L"[TrayIcon] ERROR: Shell_NotifyIconW(NIM_MODIFY icon) failed state={0} size={1} frame={2} "
                        L"hIcon=0x{3:X} "
                        L"lastError={4}",
                        TrayIconStateToString(state),
                        SIZES[sizeIdx],
                        connectingFrame,
                        reinterpret_cast<uintptr_t>(hIcon),
                        lastError);
            return false;
        } else {
            m_iconDirty = false;
            m_tooltipDirty = false;
            if (logSuccess) {
                m_log.Trace(L"[TrayIcon] Shell_NotifyIconW(NIM_MODIFY icon) ok state={0} size={1} frame={2} "
                            L"hIcon=0x{3:X} lastError={4}",
                            TrayIconStateToString(state),
                            SIZES[sizeIdx],
                            connectingFrame,
                            reinterpret_cast<uintptr_t>(hIcon),
                            lastError);
            }
            return true;
        }
    } else {
        m_log.Trace(L"[TrayIcon] RefreshIcon skipped shell update; not registered state={0}",
                    TrayIconStateToString(state));
        return false;
    }
}

bool TrayIcon::ApplyPendingUpdates() {
    if (!m_initialized) return false;

    if (!m_registered) {
        SetLastError(ERROR_SUCCESS);
        if (!Shell_NotifyIconW(NIM_ADD, &m_nid)) {
            m_iconDirty = true;
            m_tooltipDirty = true;
            m_log.Trace(L"[TrayIcon] ERROR: pending NIM_ADD retry failed lastError={0}", GetLastError());
            return false;
        }
        SetLastError(ERROR_SUCCESS);
        const BOOL versionSet = Shell_NotifyIconW(NIM_SETVERSION, &m_nid);
        m_log.Trace(L"[TrayIcon] Pending NIM_ADD retry succeeded versionSet={0} lastError={1}",
                    versionSet != FALSE,
                    GetLastError());
        m_registered = true;
        m_iconDirty = false;
        m_tooltipDirty = false;
        return true;
    }

    if (!m_iconDirty && !m_tooltipDirty) return true;
    SetLastError(ERROR_SUCCESS);
    if (!Shell_NotifyIconW(NIM_MODIFY, &m_nid)) {
        m_log.Trace(L"[TrayIcon] ERROR: pending NIM_MODIFY retry failed lastError={0}", GetLastError());
        return false;
    }
    m_iconDirty = false;
    m_tooltipDirty = false;
    m_log.Trace(L"[TrayIcon] Pending shell update retry succeeded");
    return true;
}

wil::unique_hicon TrayIcon::CreateIconFromImage(Gdiplus::Bitmap& source, int size, Gdiplus::Color color) {
    Gdiplus::Bitmap bitmap(size, size, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics graphics(&bitmap);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        graphics.Clear(Gdiplus::Color(0, 0, 0, 0));

        float r = color.GetR() / 255.0f;
        float g = color.GetG() / 255.0f;
        float b = color.GetB() / 255.0f;

        Gdiplus::ColorMatrix matrix = {{
            {r, 0.0f, 0.0f, 0.0f, 0.0f},
            {0.0f, g, 0.0f, 0.0f, 0.0f},
            {0.0f, 0.0f, b, 0.0f, 0.0f},
            {0.0f, 0.0f, 0.0f, 1.0f, 0.0f},
            {0.0f, 0.0f, 0.0f, 0.0f, 1.0f},
        }};

        Gdiplus::ImageAttributes attrs;
        attrs.SetColorMatrix(&matrix, Gdiplus::ColorMatrixFlagsDefault, Gdiplus::ColorAdjustTypeBitmap);

        Gdiplus::RectF destRect(0.0f, 0.0f, static_cast<Gdiplus::REAL>(size), static_cast<Gdiplus::REAL>(size));
        graphics.DrawImage(&source,
                           destRect,
                           0.0f,
                           0.0f,
                           static_cast<Gdiplus::REAL>(source.GetWidth()),
                           static_cast<Gdiplus::REAL>(source.GetHeight()),
                           Gdiplus::UnitPixel,
                           &attrs);
    }

    HICON hIcon = CreateHIconFromBitmap(bitmap);
    return wil::unique_hicon(hIcon);
}
