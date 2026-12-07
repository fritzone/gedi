#pragma once
#include "DialogBase.h"
#include "Renderer.h"
#include <string>
#include <vector>

// ═══════════════════════════════════════════════════════════════════════════════
// QuestionDialog
//
// Shows a modal yes/no question dialog.
//
// Returns:
//    1  - Yes
//    0  - No
//   -1  - ESC / dismissed without a choice
//
// Keys accepted:
//   Left / Right / Tab / Shift-Tab  - toggle between Yes and No
//   Enter / Space                   - activate focused button
//   Y / y   (or Alt+Y)              - activate Yes directly
//   N / n   (or Alt+N)              - activate No directly
//   ESC                             - dismiss, return -1
// ═══════════════════════════════════════════════════════════════════════════════

class QuestionDialog : private DialogBase {
public:
    static int ask(Renderer&          renderer,
                   const std::string& question,
                   const std::string& info = "");

private:
    QuestionDialog(const std::string& question,
                   const std::string& info);
    // The base class needs the size before any member is built, so the layout
    // is worked out first and handed to this one.
    struct Layout;
    explicit QuestionDialog(Layout layout);

    void onInit() override;
    void onDraw(Renderer& renderer, int startx, int starty) override;

    // Y/N direct keypresses (no Alt needed) - reach here via dispatchChar
    // fall-through when no input field is focused.
    HandleResult onKey(wint_t ch) override;

    //  Layout, worked out from the text before the dialog is built: a long
    //  question wraps and makes the box taller instead of running through its
    //  frame and across the screen.
    struct Layout {
        int w = 0, h = 0;
        std::vector<std::string> lines;   // the question, wrapped
        std::string info;                 // shortened to fit, if there is one
    };
    static Layout layoutFor(const std::string& question, const std::string& info);

    //  Per-instance state
    Layout layout_;
};
