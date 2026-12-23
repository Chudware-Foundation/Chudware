#pragma once
#include <cstddef>
#include <string>
#include <vector>

// Copying a chat message together with its pictures. The message text only holds "[Image #1]"
// where a picture sits, so a text-only copy lost every picture.
namespace ui::copilot {

struct ClipboardPicture {
    std::string mime;   // "image/png", "image/jpeg", ...
    std::string bytes;  // the encoded file
    int width = 0;      // 0 when the size is unknown
    int height = 0;
};

// The message as an HTML fragment / a Windows "HTML Format" block / an RTF document, with each
// picture at its marker and the ones no marker names at the end. An empty `bytes` keeps the marker.
std::string messageHtml(const std::string& text, const std::vector<ClipboardPicture>& pictures);
std::string clipboardHtmlBlock(const std::string& fragment);
std::string messageRtf(const std::string& text, const std::vector<ClipboardPicture>& pictures);

// Put the text and its pictures on the system clipboard. False when nothing was written, or on a
// platform whose clipboard tools hold one format at a time: copy the text alone then.
bool copyMessageWithPictures(const std::string& text, const std::vector<std::string>& imagePaths);

// Remember the message last copied, so pasting it into the composer brings the pictures back.
void rememberCopiedMessage(const std::string& text, const std::vector<std::string>& imagePaths);
// True when the clipboard text is that message. `insert` is its text with the markers numbered
// after the `offset` pictures the composer already holds; `imagePaths` are the pictures to add.
bool copiedMessageForPaste(const std::string& clipboardText, std::size_t offset,
                           std::string& insert, std::vector<std::string>& imagePaths);

}  // namespace ui::copilot
