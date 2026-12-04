// Integration tests for the Win32 clipboard image formats published by
// clipboard_ops — issue #21.
//
// Two paths are covered end to end:
//
//   immediate:  BgraToPng → WriteClipboardImagePng → OpenClipboard /
//               GetClipboardData → PngToBgra
//   delayed:    AnnounceDelayedFormatsForType → GetClipboardData delivers
//               WM_RENDERFORMAT to our hidden owner window →
//               RenderImageDuringWmRenderFormat → the reader gets bytes
//
// In both cases the reader must see three formats:
//   CF_DIBV5  — BITMAPV5HEADER blob (bV5Size == sizeof(BITMAPV5HEADER))
//   CF_DIB    — plain 40-byte BITMAPINFOHEADER, positive biHeight,
//               BI_RGB 32bpp, pixel rows bottom-up starting at byte 40
//   "PNG"     — real PNG bytes (signature + PngToBgra round trip); for a
//               PNG source they are the exact input bytes, and a non-PNG
//               source (BMP file image) must still be re-encoded as PNG,
//               never forwarded raw.
//
// This exe (clipboard_helper_paste_roundtrip_test) links main.cpp, which
// only walks the test registry. OLE/COM is initialised per test the same
// way paste_roundtrip_test.cpp does it, and the cached thread_local WIC
// factory is released before OleUninitialize (the ordering wic_image.h
// documents as mandatory).

#include "clipboard_ops.h"
#include "test_lite.h"
#include "wic_image.h"

#include <windows.h>
#include <ole2.h>      // OleInitialize / OleUninitialize
#include <objbase.h>   // CoInitializeEx (via OleInitialize)
#include <wingdi.h>    // BITMAPFILEHEADER, BITMAPINFOHEADER, BITMAPV5HEADER

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ch = leviathan::clipboard_helper;

namespace {

// ─── Owner window that answers WM_RENDERFORMAT ────────────────────────────

const wchar_t* const kOwnerClassName = L"ClipboardHelperImageTestOwner";

struct OwnerState {
    const std::uint8_t* png{nullptr};
    std::size_t         png_len{0};
    bool                last_render_ok{false};
};

LRESULT CALLBACK ImageOwnerProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_RENDERFORMAT: {
            auto* state = reinterpret_cast<OwnerState*>(
                ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (state == nullptr || state->png == nullptr) return 0;
            const UINT format = static_cast<UINT>(wparam);
            // The OS holds the clipboard open here; the callee must not
            // call OpenClipboard itself.
            state->last_render_ok =
                ch::RenderImageDuringWmRenderFormat(format, state->png, state->png_len);
            return 0;
        }
        case WM_RENDERALLFORMATS:
            // The tests empty the clipboard before destroying the window,
            // so there is nothing left to materialise.
            return 0;
        default:
            return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

bool EnsureOwnerClassRegistered() {
    static const bool registered = []() {
        WNDCLASSEXW wc{};
        wc.cbSize        = static_cast<UINT>(sizeof(WNDCLASSEXW));
        wc.lpfnWndProc   = &ImageOwnerProc;
        wc.hInstance     = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kOwnerClassName;
        if (::RegisterClassExW(&wc) != 0) return true;
        return ::GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }();
    return registered;
}

class HiddenOwnerWindow {
public:
    HiddenOwnerWindow() {
        if (!EnsureOwnerClassRegistered()) return;
        hwnd_ = ::CreateWindowExW(0, kOwnerClassName, L"clipboard-image-test-owner",
                                  WS_OVERLAPPED, 0, 0, 0, 0,
                                  nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
        if (hwnd_ != nullptr) {
            ::SetWindowLongPtrW(hwnd_, GWLP_USERDATA,
                                reinterpret_cast<LONG_PTR>(&state_));
        }
    }
    ~HiddenOwnerWindow() {
        if (hwnd_ != nullptr) ::DestroyWindow(hwnd_);
    }
    HiddenOwnerWindow(const HiddenOwnerWindow&) = delete;
    HiddenOwnerWindow& operator=(const HiddenOwnerWindow&) = delete;

    HWND hwnd() const { return hwnd_; }

    void SetImage(const std::uint8_t* png, std::size_t len) {
        state_.png = png;
        state_.png_len = len;
        state_.last_render_ok = false;
    }
    bool last_render_ok() const { return state_.last_render_ok; }

private:
    HWND       hwnd_{nullptr};
    OwnerState state_{};
};

// ─── Clipboard open / close RAII ──────────────────────────────────────────
//
// Waiting for the clipboard must keep this thread's window messages flowing.
// The owner window lives on the test thread, so while OpenClipboard is
// retried another process (clipboard history, a clipboard manager) may be
// asking the owner to render a delayed format; a bare Sleep would stall that
// request and keep the clipboard busy forever.

void PumpPendingMessagesThenWait() {
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
}

// Bounded retry: 50 × 20 ms ≈ 1 s is long enough for a transient holder and
// short enough that a permanently busy clipboard fails instead of hanging.
bool OpenClipboardWithRetries(HWND owner) {
    constexpr int kAttempts = 50;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        if (::OpenClipboard(owner)) return true;
        PumpPendingMessagesThenWait();
    }
    return false;
}

class TestClipboardScope {
public:
    explicit TestClipboardScope(HWND owner) {
        opened_ = OpenClipboardWithRetries(owner);
    }
    ~TestClipboardScope() {
        if (!opened_) return;
        ::EmptyClipboard();
        ::CloseClipboard();
    }
    TestClipboardScope(const TestClipboardScope&) = delete;
    TestClipboardScope& operator=(const TestClipboardScope&) = delete;

    bool opened() const { return opened_; }

private:
    bool opened_{false};
};

// Cleanup guard for early exits: an ASSERT_TRUE on WriteClipboardImagePng /
// AnnounceDelayedFormatsForType (or a failed clipboard open) can return
// before TestClipboardScope exists, leaving content behind. Declare this
// immediately after the owner window so it is destroyed AFTER the reading
// scope (declared later) and BEFORE the window; the reading scope has
// already closed the clipboard by then, so there is no double close.
class ClipboardEmptier {
public:
    explicit ClipboardEmptier(HWND owner) : owner_(owner) {}
    ~ClipboardEmptier() {
        // Silent best effort: a clipboard still held by another process
        // must not fail an otherwise passing test.
        if (!OpenClipboardWithRetries(owner_)) return;
        ::EmptyClipboard();
        ::CloseClipboard();
    }
    ClipboardEmptier(const ClipboardEmptier&) = delete;
    ClipboardEmptier& operator=(const ClipboardEmptier&) = delete;

private:
    HWND owner_{nullptr};
};

// ─── COM apartment + WIC lifetime ─────────────────────────────────────────
//
// OleInitialize matches the production STA and gives WIC the COM apartment
// it needs on the test thread. ResetWicFactoryForThread() must run before
// OleUninitialize, hence the explicit order in the destructor.

class ComApartmentScope {
public:
    ComApartmentScope() : hr_(::OleInitialize(nullptr)) {}
    ~ComApartmentScope() {
        ch::ResetWicFactoryForThread();
        if (SUCCEEDED(hr_)) ::OleUninitialize();
    }
    ComApartmentScope(const ComApartmentScope&) = delete;
    ComApartmentScope& operator=(const ComApartmentScope&) = delete;

    HRESULT hr() const { return hr_; }

private:
    HRESULT hr_{E_FAIL};
};

// ─── Reading helpers (clipboard must already be open) ─────────────────────

// Name the clipboard slot in failure messages: the format id alone is
// unreadable, and a NULL handle must not be reported as "wrong bytes".
std::string FormatIdText(UINT format) {
    const char* name = "registered format";
    switch (format) {
        case CF_DIB:         name = "CF_DIB"; break;
        case CF_DIBV5:       name = "CF_DIBV5"; break;
        case CF_UNICODETEXT: name = "CF_UNICODETEXT"; break;
        default: break;
    }
    return std::string(name) + " (id=" +
           std::to_string(static_cast<unsigned long>(format)) + ")";
}

std::vector<std::uint8_t> ReadFormatBytes(UINT format) {
    std::vector<std::uint8_t> out;
    const HANDLE handle = ::GetClipboardData(format);
    if (handle == nullptr) {
        // Capture the error before any allocation happens.
        const unsigned long last_error =
            static_cast<unsigned long>(::GetLastError());
        // Delayed formats can legitimately come back NULL when rendering
        // fails; say so instead of letting the caller blame the payload.
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "GetClipboardData " + FormatIdText(format) +
                                " returned NULL (GetLastError=" +
                                std::to_string(last_error) + ")");
        return out;
    }
    const void* base = ::GlobalLock(handle);
    if (base == nullptr) {
        const unsigned long last_error =
            static_cast<unsigned long>(::GetLastError());
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "GlobalLock failed for clipboard format " +
                                FormatIdText(format) + " (GetLastError=" +
                                std::to_string(last_error) + ")");
        return out;
    }
    const SIZE_T size = ::GlobalSize(handle);
    const auto* bytes = static_cast<const std::uint8_t*>(base);
    out.assign(bytes, bytes + size);
    ::GlobalUnlock(handle);
    return out;
}

// HGLOBAL blocks are frequently larger than the data they hold, so walk
// the PNG chunk structure and stop right after the IEND chunk. Trailing
// uninitialized slack must never be fed to the decoder.
std::size_t PngPayloadLength(const std::vector<std::uint8_t>& blob) {
    if (blob.size() < 8) return blob.size();
    std::size_t pos = 8;  // past the signature
    while (pos + 8 <= blob.size()) {
        const std::uint32_t chunk_len =
            (static_cast<std::uint32_t>(blob[pos]) << 24) |
            (static_cast<std::uint32_t>(blob[pos + 1]) << 16) |
            (static_cast<std::uint32_t>(blob[pos + 2]) << 8) |
            static_cast<std::uint32_t>(blob[pos + 3]);
        const std::size_t chunk_total = 12u + static_cast<std::size_t>(chunk_len);
        if (chunk_total > blob.size() - pos) return blob.size();  // truncated
        const bool is_iend = std::memcmp(blob.data() + pos + 4, "IEND", 4) == 0;
        pos += chunk_total;
        if (is_iend) return pos;
    }
    return blob.size();
}

bool StartsWithPngSignature(const std::vector<std::uint8_t>& blob) {
    const std::uint8_t signature[8] = {0x89, 0x50, 0x4E, 0x47,
                                       0x0D, 0x0A, 0x1A, 0x0A};
    if (blob.size() < 8) return false;
    return std::memcmp(blob.data(), signature, 8) == 0;
}

// ─── Fixtures ─────────────────────────────────────────────────────────────

ch::BgraImage SampleBgra() {
    // 3 × 2, top-down 32bpp BGRA. Every pixel differs, rows are not
    // symmetric, and the alpha channel varies so a channel reorder shows
    // up as a pixel mismatch.
    ch::BgraImage img;
    img.width = 3;
    img.height = 2;
    img.pixels = {
        // B     G     R     A
        0x10, 0x20, 0x30, 0xFF,
        0x40, 0x50, 0x60, 0x80,
        0x70, 0x80, 0x90, 0x00,
        0xA0, 0xB0, 0xC0, 0x40,
        0xD0, 0xE0, 0xF0, 0xFF,
        0x05, 0x15, 0x25, 0xC0,
    };
    return img;
}

// A 32bpp BI_RGB .bmp file image (BITMAPFILEHEADER + BITMAPINFOHEADER +
// bottom-up rows). WIC decodes it, so this exercises the "valid image that
// is not a PNG" path without any file I/O.
std::vector<std::uint8_t> MakeBmpFile(const ch::BgraImage& img) {
    const std::size_t header_bytes = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    const std::size_t pixel_bytes =
        static_cast<std::size_t>(img.width) * 4u * static_cast<std::size_t>(img.height);

    BITMAPFILEHEADER file{};
    file.bfType    = static_cast<WORD>(0x4D42);  // "BM"
    file.bfSize    = static_cast<DWORD>(header_bytes + pixel_bytes);
    file.bfOffBits = static_cast<DWORD>(header_bytes);

    BITMAPINFOHEADER info{};
    info.biSize        = static_cast<DWORD>(sizeof(BITMAPINFOHEADER));
    info.biWidth       = img.width;
    info.biHeight      = img.height;  // positive ⇒ rows stored bottom-up
    info.biPlanes      = 1;
    info.biBitCount    = 32;
    info.biCompression = BI_RGB;
    info.biSizeImage   = static_cast<DWORD>(pixel_bytes);

    std::vector<std::uint8_t> out(header_bytes + pixel_bytes, 0);
    std::memcpy(out.data(), &file, sizeof(file));
    std::memcpy(out.data() + sizeof(file), &info, sizeof(info));

    const std::size_t row_bytes = static_cast<std::size_t>(img.width) * 4u;
    for (int r = 0; r < img.height; ++r) {
        const std::uint8_t* src =
            img.pixels.data() + static_cast<std::size_t>(img.height - 1 - r) * row_bytes;
        std::memcpy(out.data() + header_bytes + static_cast<std::size_t>(r) * row_bytes,
                    src, row_bytes);
    }
    return out;
}

// ─── Verification helpers ─────────────────────────────────────────────────

bool CheckDibHeader(const std::vector<std::uint8_t>& blob, int width, int height) {
    if (blob.size() < sizeof(BITMAPINFOHEADER)) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "CF_DIB blob is smaller than a BITMAPINFOHEADER");
        return false;
    }
    const auto* h = reinterpret_cast<const BITMAPINFOHEADER*>(blob.data());
    const std::size_t pixel_bytes =
        static_cast<std::size_t>(width) * 4u * static_cast<std::size_t>(height);

    EXPECT_EQ(static_cast<unsigned>(h->biSize), 40u);
    EXPECT_EQ(h->biWidth, static_cast<LONG>(width));
    // Positive biHeight ⇒ bottom-up rows, exactly as Contract A stores them.
    EXPECT_EQ(h->biHeight, static_cast<LONG>(height));
    EXPECT_EQ(static_cast<unsigned>(h->biPlanes), 1u);
    EXPECT_EQ(static_cast<unsigned>(h->biBitCount), 32u);
    EXPECT_EQ(static_cast<unsigned>(h->biCompression), static_cast<unsigned>(BI_RGB));
    EXPECT_EQ(static_cast<unsigned>(h->biSizeImage),
              static_cast<unsigned>(pixel_bytes));

    if (blob.size() < sizeof(BITMAPINFOHEADER) + pixel_bytes) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "CF_DIB blob has no room for the bottom-up pixel rows");
        return false;
    }
    return true;
}

bool CheckDibRows(const std::vector<std::uint8_t>& blob, const ch::BgraImage& img) {
    if (!CheckDibHeader(blob, img.width, img.height)) return false;

    const std::size_t row_bytes = static_cast<std::size_t>(img.width) * 4u;
    const std::uint8_t* pixels = blob.data() + sizeof(BITMAPINFOHEADER);
    for (int r = 0; r < img.height; ++r) {
        const std::uint8_t* want =
            img.pixels.data() + static_cast<std::size_t>(img.height - 1 - r) * row_bytes;
        if (std::memcmp(pixels + static_cast<std::size_t>(r) * row_bytes, want,
                        row_bytes) != 0) {
            ::test_lite::FailAt(__FILE__, __LINE__,
                                "CF_DIB stored row does not match the bottom-up source row");
            return false;
        }
    }
    return true;
}

bool CheckDibV5(const std::vector<std::uint8_t>& blob, const ch::BgraImage& img) {
    if (blob.size() < sizeof(BITMAPV5HEADER)) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "CF_DIBV5 blob is smaller than a BITMAPV5HEADER");
        return false;
    }
    const auto* h = reinterpret_cast<const BITMAPV5HEADER*>(blob.data());
    EXPECT_EQ(static_cast<unsigned>(h->bV5Size),
              static_cast<unsigned>(sizeof(BITMAPV5HEADER)));
    EXPECT_EQ(h->bV5Width, static_cast<LONG>(img.width));
    const LONG abs_height = h->bV5Height < 0 ? -h->bV5Height : h->bV5Height;
    EXPECT_EQ(abs_height, static_cast<LONG>(img.height));
    return true;
}

bool CheckPngFormatPixels(const std::vector<std::uint8_t>& blob,
                          const ch::BgraImage& img) {
    if (!StartsWithPngSignature(blob)) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "\"PNG\" clipboard blob does not start with the PNG signature");
        return false;
    }
    ch::BgraImage decoded;
    if (!ch::PngToBgra(blob.data(), PngPayloadLength(blob), decoded)) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "\"PNG\" clipboard blob does not decode via PngToBgra");
        return false;
    }
    EXPECT_EQ(decoded.width, img.width);
    EXPECT_EQ(decoded.height, img.height);
    if (decoded.pixels.size() != img.pixels.size()) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "\"PNG\" blob decodes to a different pixel count");
        return false;
    }
    if (std::memcmp(decoded.pixels.data(), img.pixels.data(), img.pixels.size()) != 0) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "\"PNG\" blob decodes to different pixels");
        return false;
    }
    return true;
}

bool CheckPngFormatDimensions(const std::vector<std::uint8_t>& blob,
                              int width, int height) {
    if (!StartsWithPngSignature(blob)) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "\"PNG\" blob is not a PNG (signature mismatch)");
        return false;
    }
    ch::BgraImage decoded;
    if (!ch::PngToBgra(blob.data(), PngPayloadLength(blob), decoded)) {
        ::test_lite::FailAt(__FILE__, __LINE__,
                            "\"PNG\" blob does not decode via PngToBgra");
        return false;
    }
    EXPECT_EQ(decoded.width, width);
    EXPECT_EQ(decoded.height, height);
    return true;
}

}  // namespace

#define REQUIRE_CLIPBOARD_OPEN(scope)                                           \
    do {                                                                        \
        if (!(scope).opened()) {                                                \
            ::test_lite::FailAt(__FILE__, __LINE__,                             \
                "OpenClipboard failed after several retries (clipboard busy)"); \
            return;                                                             \
        }                                                                       \
    } while (0)

// ─── "PNG" format registration ────────────────────────────────────────────

TEST(ImageClipboard, GetCfPngMatchesRegisteredPngFormat) {
    const UINT expected = ::RegisterClipboardFormatW(L"PNG");
    ASSERT_TRUE(expected != 0);
    EXPECT_EQ(ch::GetCfPng(), expected);
}

// ─── Immediate path: WriteClipboardImagePng ───────────────────────────────

TEST(ImageClipboard, ImmediatePathPublishesCfDib) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    ASSERT_TRUE(ch::WriteClipboardImagePng(owner.hwnd(), png.data(), png.size()));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto dib = ReadFormatBytes(CF_DIB);
    ASSERT_TRUE(CheckDibRows(dib, img));
}

TEST(ImageClipboard, ImmediatePathPublishesPngFormat) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    ASSERT_TRUE(ch::WriteClipboardImagePng(owner.hwnd(), png.data(), png.size()));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto blob = ReadFormatBytes(ch::GetCfPng());
    // For a PNG source the clipboard holds the original bytes verbatim
    // (the HGLOBAL may be larger, so only the prefix is compared).
    ASSERT_TRUE(blob.size() >= png.size());
    EXPECT_EQ(std::memcmp(blob.data(), png.data(), png.size()), 0);
    ASSERT_TRUE(CheckPngFormatPixels(blob, img));
}

TEST(ImageClipboard, ImmediatePathPublishesCfDibV5) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    ASSERT_TRUE(ch::WriteClipboardImagePng(owner.hwnd(), png.data(), png.size()));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto blob = ReadFormatBytes(CF_DIBV5);
    ASSERT_TRUE(CheckDibV5(blob, img));
}

// ─── Delayed path: AnnounceDelayedFormatsForType / WM_RENDERFORMAT ───────

TEST(ImageClipboard, DelayedPathPublishesCfDib) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    owner.SetImage(png.data(), png.size());
    ASSERT_TRUE(ch::AnnounceDelayedFormatsForType(
        owner.hwnd(), ch::proto::ClipboardContentType::Image));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    // GetClipboardData on a delayed format delivers WM_RENDERFORMAT to the
    // owner window synchronously on this thread.
    const auto dib = ReadFormatBytes(CF_DIB);
    ASSERT_TRUE(CheckDibRows(dib, img));
    EXPECT_TRUE(owner.last_render_ok());
}

TEST(ImageClipboard, DelayedPathPublishesPngFormat) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    owner.SetImage(png.data(), png.size());
    ASSERT_TRUE(ch::AnnounceDelayedFormatsForType(
        owner.hwnd(), ch::proto::ClipboardContentType::Image));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto blob = ReadFormatBytes(ch::GetCfPng());
    ASSERT_TRUE(blob.size() >= png.size());
    EXPECT_EQ(std::memcmp(blob.data(), png.data(), png.size()), 0);
    ASSERT_TRUE(CheckPngFormatPixels(blob, img));
    EXPECT_TRUE(owner.last_render_ok());
}

TEST(ImageClipboard, DelayedPathPublishesCfDibV5) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    owner.SetImage(png.data(), png.size());
    ASSERT_TRUE(ch::AnnounceDelayedFormatsForType(
        owner.hwnd(), ch::proto::ClipboardContentType::Image));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto blob = ReadFormatBytes(CF_DIBV5);
    ASSERT_TRUE(CheckDibV5(blob, img));
    EXPECT_TRUE(owner.last_render_ok());
}

// ─── Regression: delayed CF_DIB must be a plain BITMAPINFOHEADER ─────────

TEST(ImageClipboard, RegressionDelayedCfDibUses40ByteBitmapInfoHeader) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    owner.SetImage(png.data(), png.size());
    ASSERT_TRUE(ch::AnnounceDelayedFormatsForType(
        owner.hwnd(), ch::proto::ClipboardContentType::Image));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto dib = ReadFormatBytes(CF_DIB);
    ASSERT_TRUE(dib.size() >= sizeof(BITMAPINFOHEADER));
    const auto* h = reinterpret_cast<const BITMAPINFOHEADER*>(dib.data());

    // The original bug: the CF_DIB slot was served a 124-byte
    // BITMAPV5HEADER blob with a negative biHeight, so decoders bailed.
    EXPECT_EQ(static_cast<unsigned>(h->biSize), 40u);
    EXPECT_NE(static_cast<unsigned>(h->biSize),
              static_cast<unsigned>(sizeof(BITMAPV5HEADER)));
    EXPECT_GT(h->biHeight, 0);
    EXPECT_EQ(h->biHeight, static_cast<LONG>(img.height));
}

// ─── Non-PNG source (BMP file image) ─────────────────────────────────────

TEST(ImageClipboard, ImmediatePathNonPngSourcePublishesRealPng) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    const std::vector<std::uint8_t> bmp = MakeBmpFile(img);

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    ASSERT_TRUE(ch::WriteClipboardImagePng(owner.hwnd(), bmp.data(), bmp.size()));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto blob = ReadFormatBytes(ch::GetCfPng());
    // Must be re-encoded PNG bytes, never the raw BMP input.
    ASSERT_TRUE(CheckPngFormatDimensions(blob, img.width, img.height));
    const auto dib = ReadFormatBytes(CF_DIB);
    ASSERT_TRUE(CheckDibHeader(dib, img.width, img.height));
}

TEST(ImageClipboard, DelayedPathNonPngSourcePublishesRealPng) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    const std::vector<std::uint8_t> bmp = MakeBmpFile(img);

    HiddenOwnerWindow owner;
    ASSERT_TRUE(owner.hwnd() != nullptr);
    // Outlives the reading scope below and empties the clipboard even when
    // a later assertion returns early.
    [[maybe_unused]] ClipboardEmptier clipboard_guard(owner.hwnd());
    owner.SetImage(bmp.data(), bmp.size());
    ASSERT_TRUE(ch::AnnounceDelayedFormatsForType(
        owner.hwnd(), ch::proto::ClipboardContentType::Image));

    TestClipboardScope clip(nullptr);
    REQUIRE_CLIPBOARD_OPEN(clip);

    const auto blob = ReadFormatBytes(ch::GetCfPng());
    ASSERT_TRUE(CheckPngFormatDimensions(blob, img.width, img.height));
    const auto dib = ReadFormatBytes(CF_DIB);
    ASSERT_TRUE(CheckDibHeader(dib, img.width, img.height));
}

// ─── Render helper rejects formats it cannot serve ───────────────────────

TEST(ImageClipboard, RenderImageDuringWmRenderFormatRejectsUnsupportedFormat) {
    ComApartmentScope com;
    ASSERT_TRUE(SUCCEEDED(com.hr()));

    const ch::BgraImage img = SampleBgra();
    std::vector<std::uint8_t> png;
    ASSERT_TRUE(ch::BgraToPng(img, png));

    EXPECT_FALSE(ch::RenderImageDuringWmRenderFormat(CF_UNICODETEXT,
                                                     png.data(), png.size()));
}
