// A chat message with pictures on the system clipboard. Windows holds several formats at once and
// each program takes the one it understands: rich text for Word, HTML for browsers and mail, the
// picture files for chat programs and folders, plain text for everything else. The Linux clipboard
// tools offer one format at a time, so there the text is copied alone. Pasting back into the
// composer restores the pictures on every platform.

#include "ui/copilot/message_clipboard.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <system_error>

#include "stb_image.h"
#include "stb_image_write.h"
#include "ui/copilot/inline_image_refs.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>  // DROPFILES
#endif

namespace ui::copilot {
namespace {

std::string copiedText;
std::vector<std::string> copiedPaths;

std::string withoutCr(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
    return s;
}

// Calls `prose` and `picture` in reading order.
void walkMessage(const std::string& text, const std::vector<ClipboardPicture>& pictures,
                 const std::function<void(const std::string&)>& prose,
                 const std::function<void(const ClipboardPicture&, std::size_t)>& picture) {
    std::vector<bool> placed(pictures.size(), false);
    std::size_t cursor = 0;
    for (const InlineImageRef& ref : inlineImageRefs(text, pictures.size())) {
        if (pictures[ref.image].bytes.empty()) continue;
        prose(text.substr(cursor, ref.begin - cursor));
        picture(pictures[ref.image], ref.image);
        placed[ref.image] = true;
        cursor = ref.end;
    }
    prose(text.substr(cursor));
    for (std::size_t i = 0; i < pictures.size(); ++i)
        if (!placed[i] && !pictures[i].bytes.empty()) picture(pictures[i], i);
}

std::string base64(const std::string& in) {
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < in.size(); i += 3) {
        const std::size_t left = in.size() - i;
        const std::uint32_t v = (std::uint32_t)(unsigned char)in[i] << 16 |
            (left > 1 ? (std::uint32_t)(unsigned char)in[i + 1] << 8 : 0u) |
            (left > 2 ? (std::uint32_t)(unsigned char)in[i + 2] : 0u);
        out += table[v >> 18];
        out += table[v >> 12 & 63];
        out += left > 1 ? table[v >> 6 & 63] : '=';
        out += left > 2 ? table[v & 63] : '=';
    }
    return out;
}

// Next code point of valid UTF-8; a broken byte becomes U+FFFD.
std::uint32_t nextCodePoint(const std::string& s, std::size_t& i) {
    const unsigned char c = (unsigned char)s[i++];
    if (c < 0x80) return c;
    const int more = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xC0 && c < 0xE0 ? 1 : 0;
    if (!more || i + (std::size_t)more > s.size()) return 0xFFFD;
    std::uint32_t v = c & (0x3Fu >> more);
    for (int k = 0; k < more; ++k) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) return 0xFFFD;
        v = v << 6 | ((unsigned char)s[i++] & 0x3Fu);
    }
    return v;
}

ClipboardPicture loadPicture(const std::string& path) {
    ClipboardPicture picture;
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
    if (!file) return picture;
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto* data = reinterpret_cast<const stbi_uc*>(bytes.data());
    int channels = 0;
    if (bytes.compare(0, 4, "\x89PNG") == 0) picture.mime = "image/png";
    else if (bytes.compare(0, 2, "\xFF\xD8") == 0) picture.mime = "image/jpeg";
    if (!picture.mime.empty()) {
        if (!stbi_info_from_memory(data, (int)bytes.size(), &picture.width, &picture.height, &channels))
            return {};
        picture.bytes = std::move(bytes);
        return picture;
    }
    // Rich text takes only PNG and JPEG, so anything else that decodes becomes a PNG.
    if (stbi_uc* pixels = stbi_load_from_memory(data, (int)bytes.size(), &picture.width,
                                                &picture.height, &channels, 4)) {
        stbi_write_png_to_func([](void* out, void* chunk, int size) {
            static_cast<std::string*>(out)->append(static_cast<char*>(chunk), (std::size_t)size);
        }, &picture.bytes, picture.width, picture.height, 4, pixels, picture.width * 4);
        stbi_image_free(pixels);
        picture.mime = "image/png";
    } else if (bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0) {
        picture.mime = "image/webp";  // browsers show it; rich text leaves it out
        picture.bytes = std::move(bytes);
    }
    return picture;
}

}  // namespace

std::string messageHtml(const std::string& text, const std::vector<ClipboardPicture>& pictures) {
    std::string out = "<div>";
    walkMessage(text, pictures, [&](const std::string& prose) {
        for (const char c : prose) {
            if (c == '&') out += "&amp;";
            else if (c == '<') out += "&lt;";
            else if (c == '>') out += "&gt;";
            else if (c == '\n') out += "<br>";
            else if (c != '\r') out += c;
        }
    }, [&](const ClipboardPicture& p, std::size_t index) {
        out += "<br><img alt=\"Image " + std::to_string(index + 1) + "\"";
        if (p.width > 0 && p.height > 0)
            out += " width=\"" + std::to_string(p.width) + "\" height=\"" +
                   std::to_string(p.height) + "\"";
        out += " src=\"data:" + p.mime + ";base64," + base64(p.bytes) + "\"><br>";
    });
    return out + "</div>";
}

std::string clipboardHtmlBlock(const std::string& fragment) {
    // The header gives byte offsets into the block that contains it, so every number is ten wide.
    static const char format[] =
        "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\n"
        "StartFragment:%010zu\r\nEndFragment:%010zu\r\n";
    const std::string open = "<html><body>\r\n<!--StartFragment-->";
    const std::string close = "<!--EndFragment-->\r\n</body></html>";
    char header[160];
    const std::size_t zero = 0;
    const std::size_t size =
        (std::size_t)std::snprintf(header, sizeof(header), format, zero, zero, zero, zero);
    const std::size_t begin = size + open.size();
    const std::size_t end = begin + fragment.size();
    std::snprintf(header, sizeof(header), format, size, end + close.size(), begin, end);
    return header + open + fragment + close;
}

std::string messageRtf(const std::string& text, const std::vector<ClipboardPicture>& pictures) {
    std::string out = "{\\rtf1\\ansi\\ansicpg1252\\deff0\\uc1{\\fonttbl{\\f0\\fswiss Calibri;}}\\f0\\fs22 ";
    walkMessage(text, pictures, [&](const std::string& prose) {
        for (std::size_t i = 0; i < prose.size();) {
            const std::uint32_t c = nextCodePoint(prose, i);
            const auto unit = [&](std::uint32_t u) {
                out += "\\u" + std::to_string((int)(std::int16_t)(std::uint16_t)u) + "?";
            };
            if (c == '\\' || c == '{' || c == '}') { out += '\\'; out += (char)c; }
            else if (c == '\n') out += "\\par\n";
            else if (c == '\t') out += "\\tab ";
            else if (c < 0x20) continue;
            else if (c < 0x80) out += (char)c;
            else if (c < 0x10000) unit(c);
            else { unit(0xD800 + ((c - 0x10000) >> 10)); unit(0xDC00 + ((c - 0x10000) & 0x3FF)); }
        }
    }, [&](const ClipboardPicture& p, std::size_t index) {
        const char* kind = p.mime == "image/png" ? "\\pngblip" : p.mime == "image/jpeg" ? "\\jpegblip" : nullptr;
        if (!kind || p.width <= 0 || p.height <= 0) { out += inlineImageMarker(index); return; }
        // 15 twips a pixel, held to the 6.5 inches of text on a letter page.
        const double scale = std::min(1.0, 9360.0 / (15.0 * p.width));
        out += "\\par{\\pict" + std::string(kind) + "\\picw" + std::to_string(p.width) +
               "\\pich" + std::to_string(p.height) +
               "\\picwgoal" + std::to_string((int)(15.0 * p.width * scale)) +
               "\\pichgoal" + std::to_string((int)(15.0 * p.height * scale)) + "\n";
        static const char hex[] = "0123456789abcdef";
        for (std::size_t i = 0; i < p.bytes.size(); ++i) {
            out += hex[(unsigned char)p.bytes[i] >> 4];
            out += hex[(unsigned char)p.bytes[i] & 15];
            if (i % 64 == 63) out += '\n';
        }
        out += "}\\par\n";
    });
    return out + "}";
}

void rememberCopiedMessage(const std::string& text, const std::vector<std::string>& imagePaths) {
    copiedText = withoutCr(text);
    copiedPaths = imagePaths;
}

bool copiedMessageForPaste(const std::string& clipboardText, std::size_t offset,
                           std::string& insert, std::vector<std::string>& imagePaths) {
    if (copiedPaths.empty() || withoutCr(clipboardText) != copiedText) return false;
    insert.clear();
    imagePaths.clear();
    std::vector<std::size_t> number(copiedPaths.size(), 0);  // 1-based place in the new roster
    const auto marker = [&](std::size_t image) {
        if (!number[image]) {
            imagePaths.push_back(copiedPaths[image]);
            number[image] = offset + imagePaths.size();
        }
        return inlineImageMarker(number[image] - 1);
    };
    const auto exists = [](const std::string& path) {
        std::error_code ec;
        return !path.empty() && std::filesystem::is_regular_file(std::filesystem::u8path(path), ec);
    };
    std::size_t cursor = 0;
    for (const InlineImageRef& ref : inlineImageRefs(copiedText, copiedPaths.size())) {
        if (!exists(copiedPaths[ref.image])) continue;
        insert += copiedText.substr(cursor, ref.begin - cursor) + marker(ref.image);
        cursor = ref.end;
    }
    insert += copiedText.substr(cursor);
    for (std::size_t i = 0; i < copiedPaths.size(); ++i)
        if (!number[i] && exists(copiedPaths[i])) insert += marker(i);
    if (imagePaths.empty()) insert.clear();  // every picture is gone: paste it as plain text
    return !imagePaths.empty();
}

#if defined(_WIN32)

namespace {

std::wstring wide(const std::string& s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring out((std::size_t)n, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

bool offer(UINT format, const void* data, std::size_t size) {
    HGLOBAL block = ::GlobalAlloc(GMEM_MOVEABLE, size);
    if (!block) return false;
    if (void* p = ::GlobalLock(block)) {
        std::copy_n(static_cast<const char*>(data), size, static_cast<char*>(p));
        ::GlobalUnlock(block);
        if (::SetClipboardData(format, block)) return true;  // the clipboard owns the block now
    }
    ::GlobalFree(block);
    return false;
}

}  // namespace

bool copyMessageWithPictures(const std::string& text, const std::vector<std::string>& imagePaths) {
    std::vector<ClipboardPicture> pictures;
    std::wstring files;
    for (const std::string& path : imagePaths) {
        pictures.push_back(loadPicture(path));
        if (pictures.back().bytes.empty()) continue;
        std::filesystem::path file = std::filesystem::u8path(path);
        files += file.make_preferred().wstring() + L'\0';
    }
    if (files.empty()) return false;
    const std::string html = clipboardHtmlBlock(messageHtml(text, pictures));
    const std::string rtf = messageRtf(text, pictures);

    // SetClipboardData needs an owner window, and only for the length of this call.
    HWND owner = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                   ::GetModuleHandleW(nullptr), nullptr);
    if (!owner) return false;
    bool open = false;
    for (int i = 0; i < 10 && !(open = ::OpenClipboard(owner) != FALSE); ++i) ::Sleep(5);
    bool copied = false;
    if (open && ::EmptyClipboard()) {
        const std::wstring plain = wide(text);
        // Most detailed first: a program that walks the formats in order takes the first it knows.
        offer(::RegisterClipboardFormatW(L"Rich Text Format"), rtf.c_str(), rtf.size() + 1);
        offer(::RegisterClipboardFormatW(L"HTML Format"), html.c_str(), html.size() + 1);
        DROPFILES drop{};
        drop.pFiles = sizeof(drop);
        drop.fWide = TRUE;
        std::string list(reinterpret_cast<const char*>(&drop), sizeof(drop));
        list.append(reinterpret_cast<const char*>(files.c_str()), (files.size() + 1) * sizeof(wchar_t));
        offer(CF_HDROP, list.data(), list.size());
        copied = offer(CF_UNICODETEXT, plain.c_str(), (plain.size() + 1) * sizeof(wchar_t));
    }
    if (open) ::CloseClipboard();
    ::DestroyWindow(owner);
    return copied;
}

#else

bool copyMessageWithPictures(const std::string&, const std::vector<std::string>&) { return false; }

#endif

}  // namespace ui::copilot
