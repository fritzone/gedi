#ifndef UTILS_H
#define UTILS_H

#include "platform_compat.h"
#include <string>
#include <vector>
#include <utility>

// Formats file size into a human-readable string (B, KB, MB)
std::string formatSize(off_t size);

// Formats a time_t into a YYYY-MM-DD HH:MM:SS string
std::string formatTime(time_t mod_time);

// Formats a file's mode into a standard permission string (e.g., drwxr-xr--)
std::string formatPermissions(mode_t mode);

// --- UTF-8 Conversion Utility ---
std::string wchar_to_utf8(wchar_t wc);

bool ends_with(const std::string& str, const std::string& suffix);

std::vector<std::string> wrap_text(const std::string& text, int width);

// Split on '\n' first, then word-wrap each paragraph to `width`. What every
// dialog that shows a block of text needs: a message with its own line breaks
// keeps them, and a line too long for the box is broken rather than drawn
// through the frame and off the screen.
std::vector<std::string> wrap_message(const std::string& text, int width);

std::string get_full_path(const std::string& filename_part);

std::string get_filename_from_path(const std::string& full_path);

// Enumerate selectable editor fonts (.F16) from the "fonts" directory. Returns
// (human-readable name, full path) pairs, with ("Default", "") first.
std::vector<std::pair<std::string, std::string>> listEditorFonts();

//  UTF-8 byte helpers
// The buffer stores text as UTF-8. cursor_col / char indices are byte offsets, so
// editing and rendering must step over whole multi-byte sequences (otherwise
// accented characters - ø, ä, é … - get split into bytes and corrupted).
int utf8Len(unsigned char lead);

bool utf8IsCont(unsigned char b);

// Word character for C++ navigation: identifiers are [A-Za-z0-9_]
bool isWordChar(unsigned char c);

#endif // UTILS_H
