#ifndef FILEBROWSER_H
#define FILEBROWSER_H

#include "Renderer.h"
#include "platform_compat.h"
#include <string>
#include <vector>

// 
struct FileEntry {
    std::string name;
    bool        is_directory = false;
    off_t       size         = 0;
    time_t      mod_time     = 0;
    mode_t      permissions  = 0;   // POSIX only; meaningless on Windows
    std::string owner;              // POSIX only; empty on Windows
    std::string group;              // POSIX only; empty on Windows
    std::string attrs;              // Windows only: "R H A", from the real attributes
};

// 
// A file-type filter entry shown in the "Type:" combo at the bottom of the
// open/save dialog.  pattern is a glob string (e.g. "*.gproj"); empty or "*"
// means "all files".
// 
struct FilterEntry {
    std::string label;    // e.g. "Project Files (*.gproj)"
    std::string pattern;  // e.g. "*.gproj"  (empty / "*" = all files)
};

// 
// FileBrowser - three modal browser dialogs sharing one implementation.
//
//   open()            - select an existing file; returns full path or ""
//   save()            - choose a filename to save to; returns full path or ""
//   selectDirectory() - select a directory; returns full path or ""
// 
class FileBrowser {
public:
    // title       - dialog title (default: "Open File")
    // filters     - optional list of file-type filters shown in a "Type:"
    //               combo; when empty, no combo is displayed and all files are
    //               shown.
    // initial_dir - where to start, instead of the current directory. Ignored
    //               when empty or not a directory. Useful when the process's
    //               own working directory is nowhere the user would look.
    static std::string open(Renderer& renderer,
                            const std::string& title = "Open File",
                            const std::vector<FilterEntry>& filters = {},
                            const std::string& initial_dir = "");

    static std::string save(Renderer& renderer,
                            const std::string& current_filename = "",
                            const std::vector<FilterEntry>& filters = {});

    static std::string selectDirectory(Renderer& renderer);

private:
    enum class Mode { OPEN, SAVE, SELECT_DIR };

    static std::string run(Renderer& renderer, Mode mode,
                           const std::string& initial_filename,
                           const std::string& title,
                           const std::vector<FilterEntry>& filters,
                           const std::string& initial_dir = "");

    //  Directory helpers 
    static std::vector<FileEntry> readDirectory(const std::string& path);
    static void sortEntries(std::vector<FileEntry>& entries);

    //  Drawing helpers 
    static void drawFrame       (Renderer&, int x, int y, int w, int h,
                                 const std::string& title);
    static void drawPathHeader  (Renderer&, int x, int y, int w,
                                 const std::string& path,
                                 const std::string& type_search);
    static void drawFileList    (Renderer&, int x, int y, int w, int h,
                                 const std::vector<FileEntry>& entries,
                                 int selection, int top, bool focused,
                                 bool dirs_only);
    static void drawFileDetails (Renderer&, int x, int y,
                                 const FileEntry* selected);
    static void drawInputField  (Renderer&, int x, int y, int w,
                                 const std::string& label,
                                 const std::string& value, bool focused);
    // Two buttons, or three when `extra_text` is given (the Create button of
    // the directory picker). The extra one sits left of the other two.
    static void drawButtons     (Renderer&, int x, int y, int w,
                                 const std::string& ok_text,  bool ok_sel,
                                 const std::string& can_text, bool can_sel,
                                 bool pressed,
                                 const std::string& extra_text = "",
                                 bool extra_sel = false);

    // Where the three buttons start, relative to the dialog's left edge. One
    // place, so drawing and mouse hit-testing cannot disagree.
    static int buttonX(int w, int which, bool has_extra);

    // A small modal box asking for one line of text; "" when cancelled.
    // Used for the new directory's name.
    static std::string askName(Renderer& renderer, const std::string& title,
                               const std::string& label);
};

#endif // FILEBROWSER_H
