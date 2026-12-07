#include "QuestionDialog.h"
#include "utils.h"

#include <algorithm>

// ═══════════════════════════════════════════════════════════════════════════════
// QuestionDialog.cpp
//
// Layout, sized to what it has to say:
//
//   +------------------ Question ---------------------+
//   |                                                 |
//   |  <question text, wrapped over as many rows as   |
//   |   it needs>                                     |
//   |    <info text, bold, shortened if too long>     |
//   |                                                 |
//   |           [ &Yes ]    [ &No ]                   |
//   |                                                 |
//   +-------------------------------------------------+
//
// Button positions are computed from label widths so the row stays centred
// even if the labels change.
// ═══════════════════════════════════════════════════════════════════════════════

// The box used to be a fixed 54x8 with the question drawn as one unbroken
// line, so anything longer than about fifty characters was painted straight
// through the right border and across the screen, and an embedded newline came
// out as a stray glyph. Both are the caller's normal case, so the dialog now
// measures its text first: it wraps, grows taller, and widens within limits.
static constexpr int MIN_W  = 54;   // narrower than this looks mean
static constexpr int MAX_W  = 72;   // wider than this is hard to read
static constexpr int MARGIN = 4;    // border + padding, both sides

//  Layout

QuestionDialog::Layout QuestionDialog::layoutFor(const std::string& question,
                                                 const std::string& info)
{
    Layout out;

    // Wide enough for the longest line the text wants, within the limits: the
    // text is measured against MAX_W first, so a long question widens the box
    // before it starts wrapping.
    const auto probe = wrap_message(question, MAX_W - MARGIN);
    int widest = 0;
    for (const auto& l : probe) widest = std::max(widest, (int)l.size());
    widest = std::max(widest, (int)info.size());

    out.w = std::clamp(widest + MARGIN, MIN_W, MAX_W);
    const int inner = out.w - MARGIN;

    out.lines = wrap_message(question, inner);

    // The info line is a path often enough that its tail is the useful part.
    out.info = info;
    if ((int)out.info.size() > inner - 2)
        out.info = "..." + out.info.substr(out.info.size() - (inner - 5));

    // border + blank + text + info + blank + buttons + shadow + border
    out.h = (int)out.lines.size() + (out.info.empty() ? 0 : 1) + 6;
    return out;
}

//  Constructor 

QuestionDialog::QuestionDialog(const std::string& question,
                               const std::string& info)
    : QuestionDialog(layoutFor(question, info))
{
}

QuestionDialog::QuestionDialog(Layout layout)
    : DialogBase("Question", layout.w, layout.h)
    , layout_(std::move(layout))
{
}

//  Static factory 

int QuestionDialog::ask(Renderer&          renderer,
                        const std::string& question,
                        const std::string& info)
{
    QuestionDialog dlg(question, info);
    DialogResult r = dlg.run(renderer);
    if (r.cancelled()) return -1;
    return r.as_int("answer").value_or(-1);
}

//  onInit 

void QuestionDialog::onInit()
{
    // This is a button-only dialog - the ButtonRow is the sole Tab stop.
    // focus_count=1 means Tab/Shift-Tab cycle within the row (Yes↔No),
    // handled by the special case in DialogBase::dispatchKey.
    setFocusCount(1);
    setFocus(0);
    setButtonRowFocusIndex(0);

    //  Button positions - centred, computed from label widths 
    const std::string yes_label  = " &Yes ";
    const std::string no_label   = " &No ";
    const int gap        = 4;
    const int total_w    = (int)yes_label.size() + gap + (int)no_label.size();
    const int yes_x      = (layout_.w - total_w) / 2;
    const int no_x       = yes_x + (int)yes_label.size() + gap;
    const int btn_y      = layout_.h - 3;

    addButtons(ButtonRow{
        .buttons = {
            Button{
                .label = yes_label,
                .x = yes_x, .y = btn_y,
                .on_activate = [this]() -> HandleResult {
                    result().accept();
                    result().set("answer", "1");
                    return HandleResult::CLOSE;
                }
            },
            Button{
                .label = no_label,
                .x = no_x, .y = btn_y,
                .on_activate = [this]() -> HandleResult {
                    result().accept();
                    result().set("answer", "0");
                    return HandleResult::CLOSE;
                }
            },
        },
        .inner_focus = 0,   // start with Yes highlighted
    });
}

//  onDraw 

void QuestionDialog::onDraw(Renderer& renderer, int startx, int starty)
{
    const int inner = layout_.w - MARGIN;
    int row = 2;
    for (const auto& line : layout_.lines) {
        // Belt and braces: layoutFor() already wrapped to this width, and
        // nothing is drawn past it even if that ever stops being true.
        renderer.drawText(startx + 2, starty + row++,
                          line.substr(0, std::min<size_t>(line.size(), inner)),
                          Renderer::CP_DIALOG);
    }
    if (!layout_.info.empty())
        renderer.drawText(startx + 4, starty + row,
                          layout_.info.substr(0, std::min<size_t>(layout_.info.size(),
                                                                  std::max(0, inner - 2))),
                          Renderer::CP_DIALOG, A_BOLD);
}

//  onKey 
//
// Reached for any printable character that no input field consumed
// (dispatchChar fall-through). Handles Y/N direct activation so the user
// doesn't have to press Alt - matching the original dialog's behaviour.
//
// Routes through activateButtonByIndex() so the press animation (dip + rise)
// runs before the on_activate lambda is called, exactly as for Enter.

HandleResult QuestionDialog::onKey(wint_t ch)
{
    switch (ch) {
    case 'y': case 'Y':
        activateButtonByIndex(0);       // arm Yes for the press animation
        return HandleResult::CONTINUE;  // run() will animate then call on_activate

    case 'n': case 'N':
        activateButtonByIndex(1);       // arm No for the press animation
        return HandleResult::CONTINUE;

    default:
        return HandleResult::CONTINUE;
    }
}
