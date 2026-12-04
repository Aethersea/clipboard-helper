// Tests for the CF_DIB payload builder (BuildCfDibPayload) and the PNG
// signature sniff (HasPngSignature) — issue #21.
//
// Pure-logic tests: clipboard_format.cpp is already linked into this
// binary (for the CF_HDROP / guard tests); no WIC, OLE or real clipboard
// state is touched here.
//
// Every expectation is derived from the documented contract, not from the
// implementation. CF_DIB must be a plain 40-byte BITMAPINFOHEADER
// (biCompression == BI_RGB, 32bpp, POSITIVE biHeight so the rows are
// bottom-up) followed immediately by the pixel rows, with no colour masks
// or colour table. That is the layout consumer apps can decode, and it is
// precisely what the old bug got wrong: it published a
// BITMAPV5HEADER-shaped blob into the CF_DIB slot.

#include "clipboard_ops.h"
#include "test_lite.h"
#include "wic_image.h"

#include <windows.h>
#include <wingdi.h>  // BITMAPINFOHEADER, BITMAPV5HEADER, BI_RGB, BI_BITFIELDS

#include <cstdint>
#include <cstring>
#include <vector>

using leviathan::clipboard_helper::BuildCfDibPayload;
using leviathan::clipboard_helper::HasPngSignature;
using leviathan::clipboard_helper::kMaxImageDimension;

namespace {

const BITMAPINFOHEADER* InfoHeaderOf(const std::vector<std::uint8_t>& buf) {
    return reinterpret_cast<const BITMAPINFOHEADER*>(buf.data());
}

const std::uint8_t* PixelsOf(const std::vector<std::uint8_t>& buf) {
    return buf.data() + sizeof(BITMAPINFOHEADER);
}

std::size_t PixelBytesOf(int width, int height) {
    return static_cast<std::size_t>(width) * 4u * static_cast<std::size_t>(height);
}

}  // namespace

// ─── Rejection cases ──────────────────────────────────────────────────────

TEST(BuildCfDib, ZeroWidthReturnsEmpty) {
    const std::uint8_t pixels[4] = {0, 0, 0, 0};
    EXPECT_TRUE(BuildCfDibPayload(0, 1, pixels, 4).empty());
}

TEST(BuildCfDib, ZeroHeightReturnsEmpty) {
    const std::uint8_t pixels[4] = {0, 0, 0, 0};
    EXPECT_TRUE(BuildCfDibPayload(1, 0, pixels, 4).empty());
}

TEST(BuildCfDib, NegativeWidthReturnsEmpty) {
    const std::uint8_t pixels[4] = {0, 0, 0, 0};
    EXPECT_TRUE(BuildCfDibPayload(-1, 1, pixels, 4).empty());
}

TEST(BuildCfDib, NegativeHeightReturnsEmpty) {
    const std::uint8_t pixels[4] = {0, 0, 0, 0};
    EXPECT_TRUE(BuildCfDibPayload(1, -1, pixels, 4).empty());
}

TEST(BuildCfDib, OversizedWidthReturnsEmpty) {
    const std::uint8_t pixel[4] = {0, 0, 0, 0};
    EXPECT_TRUE(BuildCfDibPayload(kMaxImageDimension + 1, 1, pixel, 4).empty());
}

TEST(BuildCfDib, OversizedHeightReturnsEmpty) {
    const std::uint8_t pixel[4] = {0, 0, 0, 0};
    EXPECT_TRUE(BuildCfDibPayload(1, kMaxImageDimension + 1, pixel, 4).empty());
}

TEST(BuildCfDib, MismatchedPixelLengthReturnsEmpty) {
    // A 2×2 image is 16 bytes; hand it 8 and it must refuse rather than
    // truncate the image or read past the caller's buffer.
    const std::vector<std::uint8_t> too_short(8, 0xAB);
    EXPECT_TRUE(BuildCfDibPayload(2, 2, too_short.data(),
                                  too_short.size()).empty());
}

TEST(BuildCfDib, ExcessPixelLengthReturnsEmpty) {
    // Extra trailing bytes are just as wrong as too few — a caller that
    // sized the buffer wrong must get a clear failure, not a partial DIB.
    const std::vector<std::uint8_t> too_long(24, 0xCD);
    EXPECT_TRUE(BuildCfDibPayload(1, 1, too_long.data(),
                                  too_long.size()).empty());
}

TEST(BuildCfDib, NullPixelBufferReturnsEmpty) {
    EXPECT_TRUE(BuildCfDibPayload(1, 1, nullptr, 4).empty());
    EXPECT_TRUE(BuildCfDibPayload(1, 1, nullptr, 0).empty());
}

// ─── Accepted boundary dimensions ─────────────────────────────────────────

TEST(BuildCfDib, MaxWidthSingleRowAccepted) {
    // 16384 × 1 accepted; stride is 65536 bytes, so the payload is
    // 40 + 65536 and there is no truncation / overflow path.
    std::vector<std::uint8_t> row(PixelBytesOf(kMaxImageDimension, 1), 0xCD);
    const auto buf = BuildCfDibPayload(kMaxImageDimension, 1, row.data(), row.size());
    ASSERT_EQ(buf.size(), sizeof(BITMAPINFOHEADER) + row.size());
    EXPECT_EQ(InfoHeaderOf(buf)->biWidth, static_cast<LONG>(kMaxImageDimension));
    EXPECT_EQ(static_cast<unsigned>(InfoHeaderOf(buf)->biHeight), 1u);
    EXPECT_EQ(static_cast<unsigned>(InfoHeaderOf(buf)->biSizeImage),
              static_cast<unsigned>(row.size()));
}

TEST(BuildCfDib, SingleColumnMaxHeightAccepted) {
    // 1 × 16384 accepted as well.
    std::vector<std::uint8_t> column(PixelBytesOf(1, kMaxImageDimension), 0xEF);
    const auto buf = BuildCfDibPayload(1, kMaxImageDimension, column.data(),
                                       column.size());
    ASSERT_EQ(buf.size(), sizeof(BITMAPINFOHEADER) + column.size());
    EXPECT_EQ(InfoHeaderOf(buf)->biWidth, static_cast<LONG>(1));
    EXPECT_EQ(InfoHeaderOf(buf)->biHeight, static_cast<LONG>(kMaxImageDimension));
    EXPECT_EQ(static_cast<unsigned>(InfoHeaderOf(buf)->biSizeImage),
              static_cast<unsigned>(column.size()));
}

// ─── Header layout for a single pixel ─────────────────────────────────────

TEST(BuildCfDib, SinglePixelBufferIsHeaderPlusOnePixel) {
    const std::uint8_t pixel[4] = {0x11, 0x22, 0x33, 0x44};
    const auto buf = BuildCfDibPayload(1, 1, pixel, 4);
    ASSERT_EQ(buf.size(), sizeof(BITMAPINFOHEADER) + static_cast<std::size_t>(4));
    // The pixel area starts immediately after the 40-byte header: no
    // colour masks, no colour table.
    EXPECT_EQ(buf.size() - sizeof(BITMAPINFOHEADER), static_cast<std::size_t>(4));
    EXPECT_EQ(std::memcmp(PixelsOf(buf), pixel, sizeof(pixel)), 0);
}

TEST(BuildCfDib, SinglePixelHeaderFields) {
    const std::uint8_t pixel[4] = {0x11, 0x22, 0x33, 0x44};
    const auto buf = BuildCfDibPayload(1, 1, pixel, 4);
    ASSERT_TRUE(buf.size() >= sizeof(BITMAPINFOHEADER));
    const BITMAPINFOHEADER* h = InfoHeaderOf(buf);

    EXPECT_EQ(static_cast<unsigned>(h->biSize), 40u);
    EXPECT_EQ(h->biWidth, static_cast<LONG>(1));
    // Positive height ⇒ bottom-up rows — the CF_DIB convention.
    EXPECT_EQ(h->biHeight, static_cast<LONG>(1));
    EXPECT_EQ(static_cast<unsigned>(h->biPlanes), 1u);
    EXPECT_EQ(static_cast<unsigned>(h->biBitCount), 32u);
    EXPECT_EQ(static_cast<unsigned>(h->biCompression), static_cast<unsigned>(BI_RGB));
    EXPECT_EQ(static_cast<unsigned>(h->biSizeImage), 4u);
    EXPECT_EQ(h->biXPelsPerMeter, 0);
    EXPECT_EQ(h->biYPelsPerMeter, 0);
    EXPECT_EQ(static_cast<unsigned>(h->biClrUsed), 0u);
    EXPECT_EQ(static_cast<unsigned>(h->biClrImportant), 0u);
}

// ─── Row order for a multi-row image ──────────────────────────────────────

TEST(BuildCfDib, TwoByThreeFlipsRowsToBottomUp) {
    // 2 × 3 image with 24 distinct byte values: every single byte differs,
    // so a re-flip, a row swap or any byte reordering inside a row is
    // caught by plain byte comparison.
    std::vector<std::uint8_t> pixels;
    pixels.reserve(24);
    for (int i = 1; i <= 24; ++i) {
        pixels.push_back(static_cast<std::uint8_t>(i));
    }
    ASSERT_EQ(pixels.size(), static_cast<std::size_t>(24));

    const auto buf = BuildCfDibPayload(2, 3, pixels.data(), pixels.size());
    ASSERT_EQ(buf.size(), sizeof(BITMAPINFOHEADER) + pixels.size());

    const BITMAPINFOHEADER* h = InfoHeaderOf(buf);
    EXPECT_EQ(h->biWidth, static_cast<LONG>(2));
    EXPECT_EQ(h->biHeight, static_cast<LONG>(3));
    EXPECT_EQ(static_cast<unsigned>(h->biSizeImage), 24u);

    // Stored row r is input row (height - 1 - r), bytes unchanged.
    const std::size_t row_bytes = 8;  // 2 pixels × 4 bytes
    const std::size_t row_count = 3;
    for (std::size_t r = 0; r < row_count; ++r) {
        const std::size_t src_row = row_count - 1 - r;
        const std::uint8_t* got = PixelsOf(buf) + r * row_bytes;
        const std::uint8_t* want = pixels.data() + src_row * row_bytes;
        EXPECT_EQ(std::memcmp(got, want, row_bytes), 0);
        // Byte-level: B,G,R,A of each pixel stay in place (no channel swap).
        for (std::size_t b = 0; b < row_bytes; ++b) {
            EXPECT_EQ(static_cast<unsigned>(got[b]),
                      static_cast<unsigned>(want[b]));
        }
    }
}

// ─── Regression tests for the original bug (CF_DIB carried a V5 blob) ─────

TEST(BuildCfDib, RegressionHeaderSizeIs40NotBitmapV5Header) {
    // The bug: the CF_DIB slot received a 124-byte BITMAPV5HEADER, so
    // decoders that trust biSize read a header they never expect and
    // bailed out. The first DWORD must be 40.
    ASSERT_EQ(static_cast<unsigned>(sizeof(BITMAPV5HEADER)), 124u);

    std::vector<std::uint8_t> pixels(12, 0x5A);  // 1 × 3 is 12 bytes
    const auto buf = BuildCfDibPayload(1, 3, pixels.data(), pixels.size());
    ASSERT_TRUE(buf.size() >= sizeof(DWORD));

    const DWORD first_dword = *reinterpret_cast<const DWORD*>(buf.data());
    EXPECT_EQ(first_dword, 40u);
    EXPECT_NE(first_dword, static_cast<DWORD>(sizeof(BITMAPV5HEADER)));
}

TEST(BuildCfDib, RegressionHeightIsPositiveBottomUp) {
    // Negative rows were the second half of the bug: a V5-style top-down
    // marker in the CF_DIB slot. CF_DIB rows are bottom-up, so biHeight
    // must be strictly positive and equal to the image height.
    std::vector<std::uint8_t> pixels(16, 0xA5);  // 2 × 2
    const auto buf = BuildCfDibPayload(2, 2, pixels.data(), pixels.size());
    ASSERT_TRUE(buf.size() >= sizeof(BITMAPINFOHEADER));

    const BITMAPINFOHEADER* h = InfoHeaderOf(buf);
    EXPECT_GT(h->biHeight, 0);
    EXPECT_EQ(h->biHeight, static_cast<LONG>(2));
}

TEST(BuildCfDib, RegressionCompressionIsRgbNotBitfields) {
    // BI_BITFIELDS without trailing masks is undecodable; CF_DIB here is
    // plain BI_RGB 32bpp, which needs no masks at all.
    std::vector<std::uint8_t> pixels(8, 0x77);  // 2 × 1
    const auto buf = BuildCfDibPayload(2, 1, pixels.data(), pixels.size());
    ASSERT_TRUE(buf.size() >= sizeof(BITMAPINFOHEADER));

    const BITMAPINFOHEADER* h = InfoHeaderOf(buf);
    EXPECT_EQ(static_cast<unsigned>(h->biCompression), static_cast<unsigned>(BI_RGB));
    EXPECT_NE(static_cast<unsigned>(h->biCompression),
              static_cast<unsigned>(BI_BITFIELDS));
}

TEST(BuildCfDib, RegressionTotalSizeHasNoRoomForColourMasks) {
    // The whole point: 40-byte header + pixels, nothing in between. If
    // masks or a colour table crept in, the size would be larger.
    std::vector<std::uint8_t> pixels(16, 0x33);  // 2 × 2
    const auto buf = BuildCfDibPayload(2, 2, pixels.data(), pixels.size());
    ASSERT_EQ(buf.size(), sizeof(BITMAPINFOHEADER) + static_cast<std::size_t>(16));
    EXPECT_EQ(buf.size(), static_cast<std::size_t>(40) + PixelBytesOf(2, 2));
}

// ─── HasPngSignature ──────────────────────────────────────────────────────

namespace {

const std::uint8_t kPngSignature[8] = {0x89, 0x50, 0x4E, 0x47,
                                       0x0D, 0x0A, 0x1A, 0x0A};

}  // namespace

TEST(HasPngSignature, AcceptsExactSignature) {
    EXPECT_TRUE(HasPngSignature(kPngSignature, 8));
}

TEST(HasPngSignature, AcceptsLongerBufferWithSignaturePrefix) {
    std::vector<std::uint8_t> buf(kPngSignature, kPngSignature + 8);
    buf.resize(64, 0x42);
    EXPECT_TRUE(HasPngSignature(buf.data(), buf.size()));
}

TEST(HasPngSignature, RejectsNullBuffer) {
    EXPECT_FALSE(HasPngSignature(nullptr, 8));
    EXPECT_FALSE(HasPngSignature(nullptr, 0));
}

TEST(HasPngSignature, RejectsEmptyBuffer) {
    const std::uint8_t dummy = 0;
    EXPECT_FALSE(HasPngSignature(&dummy, 0));
}

TEST(HasPngSignature, RejectsSevenBytePrefix) {
    EXPECT_FALSE(HasPngSignature(kPngSignature, 7));
}

TEST(HasPngSignature, RejectsSingleDifferingByte) {
    std::uint8_t buf[8];
    const std::size_t byte_count = sizeof(buf) / sizeof(buf[0]);
    for (std::size_t i = 0; i < byte_count; ++i) {
        std::memcpy(buf, kPngSignature, sizeof(buf));
        buf[i] = static_cast<std::uint8_t>(buf[i] ^ 0xFFu);
        EXPECT_FALSE(HasPngSignature(buf, sizeof(buf)));
    }
}

TEST(HasPngSignature, RejectsJpegHeader) {
    const std::uint8_t jpeg[8] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46};
    EXPECT_FALSE(HasPngSignature(jpeg, sizeof(jpeg)));
}

TEST(HasPngSignature, RejectsRiffWebpHeader) {
    const std::uint8_t webp[12] = {'R', 'I', 'F', 'F', 0x24, 0x00, 0x00, 0x00,
                                   'W', 'E', 'B', 'P'};
    EXPECT_FALSE(HasPngSignature(webp, sizeof(webp)));
}

TEST(HasPngSignature, RejectsBmpFileHeader) {
    const std::uint8_t bmp[8] = {'B', 'M', 0x36, 0x00, 0x00, 0x00, 0x00, 0x00};
    EXPECT_FALSE(HasPngSignature(bmp, sizeof(bmp)));
}
