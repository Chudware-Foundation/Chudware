// Copying a chat message used to leave "[Image #1]" where each picture was. These check the
// formats other programs read, the paste back into the composer and, on Windows, what really
// lands on a clipboard (a private one: the test never touches the user's).

#include "ui/copilot/message_clipboard.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "stb_image_write.h"

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#endif

using namespace ui::copilot;

static int g_failures = 0;
#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);            \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

static bool has(const std::string& s, const std::string& part) {
    return s.find(part) != std::string::npos;
}

static void testFormats() {
    const std::vector<ClipboardPicture> pictures = {
        {"image/png", "Man", 20, 10}, {"image/jpeg", "Ma", 2000, 1000}, {"", "", 0, 0}};
    const std::string text = "a<b & c\n[Image #1] caf\xC3\xA9 {x} [Image #3]";

    const std::string html = messageHtml(text, pictures);
    CHECK(has(html, "a&lt;b &amp; c<br><br><img alt=\"Image 1\" width=\"20\" height=\"10\""));
    CHECK(has(html, "src=\"data:image/png;base64,TWFu\""));
    CHECK(has(html, "src=\"data:image/jpeg;base64,TWE=\""));  // no marker names it: at the end
    CHECK(!has(html, "[Image #1]"));
    CHECK(has(html, "[Image #3]"));  // its file is gone, so the marker stays

    const std::string block = clipboardHtmlBlock(html);
    size_t startHtml = 0, endHtml = 0, start = 0, end = 0;
    CHECK(std::sscanf(block.c_str(),
                      "Version:0.9 StartHTML:%zu EndHTML:%zu StartFragment:%zu EndFragment:%zu",
                      &startHtml, &endHtml, &start, &end) == 4);
    CHECK(block.compare(startHtml, 6, "<html>") == 0);
    CHECK(endHtml == block.size());
    CHECK(end >= start && block.substr(start, end - start) == html);

    const std::string rtf = messageRtf(text, pictures);
    CHECK(has(rtf, "caf\\u233? \\{x\\}"));
    CHECK(has(rtf, "{\\pict\\pngblip\\picw20\\pich10\\picwgoal300\\pichgoal150\n4d616e}"));
    CHECK(has(rtf, "\\jpegblip\\picw2000\\pich1000\\picwgoal9360\\pichgoal4680"));
    CHECK(has(messageRtf("\xF0\x9F\x98\x80", {}), "\\u-10179?\\u-8704?"));
}

static void testPasteBack(const std::string& one, const std::string& two) {
    std::string insert;
    std::vector<std::string> paths;
    rememberCopiedMessage("see [Image #2] and [Image #1]\nok", {one, two});
    CHECK(copiedMessageForPaste("see [Image #2] and [Image #1]\r\nok", 3, insert, paths));
    CHECK(insert == "see [Image #4] and [Image #5]\nok");
    CHECK((paths == std::vector<std::string>{two, one}));
    CHECK(!copiedMessageForPaste("something else", 0, insert, paths));

    rememberCopiedMessage("look", {one, "gone.png"});
    CHECK(copiedMessageForPaste("look", 0, insert, paths));
    CHECK(insert == "look[Image #1]" && paths.size() == 1);

    rememberCopiedMessage("look", {"gone.png"});
    CHECK(!copiedMessageForPaste("look", 0, insert, paths) && insert.empty());

    rememberCopiedMessage("look", {});  // "Copy text" of the same message
    CHECK(!copiedMessageForPaste("look", 0, insert, paths));
}

#if defined(_WIN32)
static std::string clipboardBytes(UINT format) {
    HANDLE h = ::GetClipboardData(format);
    if (!h) return {};
    std::string out(static_cast<const char*>(::GlobalLock(h)), ::GlobalSize(h));
    ::GlobalUnlock(h);
    return out;
}

static void testRealClipboard(const std::string& one, const std::string& two) {
    HWINSTA station = ::CreateWindowStationW(nullptr, 0, GENERIC_ALL, nullptr);
    if (!station || !::SetProcessWindowStation(station)) {
        std::printf("no private window station here (error %lu); clipboard not checked\n",
                    ::GetLastError());
        return;
    }
    HDESK desktop = ::CreateDesktopW(L"copy", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    CHECK(desktop && ::SetThreadDesktop(desktop));
    CHECK(!copyMessageWithPictures("x", {"gone.png"}));
    CHECK(copyMessageWithPictures("see [Image #1] caf\xC3\xA9", {one, two}));
    CHECK(::OpenClipboard(nullptr));
    HANDLE text = ::GetClipboardData(CF_UNICODETEXT);
    CHECK(text && std::wcscmp(static_cast<const wchar_t*>(::GlobalLock(text)),
                              L"see [Image #1] caf\u00E9") == 0);
    if (text) ::GlobalUnlock(text);
    CHECK(has(clipboardBytes(::RegisterClipboardFormatW(L"HTML Format")), "data:image/png;base64,iVBORw0KGgo"));
    CHECK(has(clipboardBytes(::RegisterClipboardFormatW(L"Rich Text Format")), "\\pngblip\\picw8\\pich6"));
    auto drop = static_cast<HDROP>(::GetClipboardData(CF_HDROP));
    CHECK(drop && ::DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) == 2);
    wchar_t name[MAX_PATH] = L"";
    CHECK(drop && ::DragQueryFileW(drop, 1, name, MAX_PATH) > 0);
    CHECK(std::filesystem::is_regular_file(name));
    ::CloseClipboard();
    std::printf("checked a real clipboard\n");
}
#endif

int main() {
    const auto dir = std::filesystem::temp_directory_path() / "chudware-test-message-clipboard";
    std::filesystem::create_directories(dir);
    const std::string one = (dir / "one.png").string(), two = (dir / "two.bmp").string();
    const std::vector<unsigned char> pixels(8 * 6 * 4, 120);
    CHECK(stbi_write_png(one.c_str(), 8, 6, 4, pixels.data(), 32));
    CHECK(stbi_write_bmp(two.c_str(), 8, 6, 4, pixels.data()));

    testFormats();
    testPasteBack(one, two);
#if defined(_WIN32)
    testRealClipboard(one, two);
#endif

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (g_failures) {
        std::printf("test_message_clipboard: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("test_message_clipboard: all checks passed\n");
    return 0;
}
