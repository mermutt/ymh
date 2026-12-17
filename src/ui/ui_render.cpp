#include "ymh/ui/ui_render.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/pixel.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>
#include <nlohmann/json.hpp>

#include "ymh/core/version.hpp"
#include "ymh/policy/path_target.hpp"
#include "ymh/session/session.hpp"
#include "ymh/ui/permission_mode.hpp"
#include "ymh/ui/render/diff_renderer.hpp"
#include "ymh/ui/render/markdown_renderer.hpp"
#include "ymh/ui/render/render_context.hpp"

namespace ymh::ui {
namespace {

using ftxui::Element;
using ftxui::Elements;

Element paint(Element element, ftxui::Color color, const Theme& theme) {
    if (!theme.color) {
        return element;
    }
    return element | ftxui::color(color);
}

Element paint_bg(Element element, ftxui::Color color, const Theme& theme) {
    if (!theme.color || !theme.user_block) {
        return element;
    }
    return element | ftxui::bgcolor(color);
}

// 17 §3 (RB-01): FTXUI has no per-line/left-only border primitive, so the user
// gutter is a custom Node that reserves two columns and draws `│` in the first
// column of every row (U-RB01-2).
class LeftBar final : public ftxui::Node {
public:
    LeftBar(Element child, ftxui::Color color, bool color_enabled)
        : ftxui::Node(Elements{std::move(child)}), color_(color), color_enabled_(color_enabled) {}

    void ComputeRequirement() override {
        ftxui::Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();
        requirement_.min_x += 2;
        requirement_.focused.box.Shift(2, 0);
    }

    void SetBox(ftxui::Box box) override {
        ftxui::Node::SetBox(box);
        box.x_min += 2;
        children_[0]->SetBox(box);
    }

    void Render(ftxui::Screen& screen) override {
        children_[0]->Render(screen);
        for (int y = box_.y_min; y <= box_.y_max; ++y) {
            ftxui::Pixel& pixel = screen.PixelAt(box_.x_min, y);
            pixel.character = "│";
            if (color_enabled_) {
                pixel.foreground_color = color_;
            }
            pixel.automerge = true;
        }
    }

private:
    ftxui::Color color_;
    bool         color_enabled_;
};

Element with_left_bar(Element element, const Theme& theme) {
    return std::make_shared<LeftBar>(std::move(element), theme.user_bar, theme.color);
}

// 48-D5.1 (Rev 2, gate HIGH-1): the composer caret is the SINGLE focus owner.
// The conversation's `focusPositionRelative` also sets `focused.enabled`, and
// FTXUI's `Focused::Prefer` resolves a tie by `component_active`; the caret sets
// it, so the terminal cursor lands on the caret instead of being overridden (and
// left Hidden). FTXUI positions the cursor from `box_.x_max/y_max`, so `SetBox`
// pins `box_` to the glyph's LEADING cell: a wide (CJK) glyph must not push the
// caret onto its trailing cell.
class CaretAnchor final : public ftxui::Node {
public:
    CaretAnchor(Element child, ftxui::Screen::Cursor::Shape shape)
        : ftxui::Node(Elements{std::move(child)}), shape_(shape) {}

    void ComputeRequirement() override {
        ftxui::Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();
        requirement_.focused.enabled = true;
        requirement_.focused.node = this;
        requirement_.focused.component_active = true;
        requirement_.focused.cursor_shape = shape_;
        requirement_.focused.box.x_min = 0;
        requirement_.focused.box.y_min = 0;
        requirement_.focused.box.x_max = requirement_.min_x - 1;
        requirement_.focused.box.y_max = requirement_.min_y - 1;
    }

    void SetBox(ftxui::Box box) override {
        ftxui::Box anchor = box;
        anchor.x_max = anchor.x_min;
        ftxui::Node::SetBox(anchor);
        children_[0]->SetBox(box);
    }

private:
    ftxui::Screen::Cursor::Shape shape_;
};

Element caret_anchor(Element element, ftxui::Screen::Cursor::Shape shape) {
    return std::make_shared<CaretAnchor>(std::move(element), shape);
}

// 60-D2: the integer analogue of FTXUI's `focusPositionRelative`. Same
// `focused.enabled = true`, same single-cell box, same default
// `component_active` (false), so 48-D5.1's caret tie-break is unchanged; only
// the box's y is an integer row instead of `int(min_y * y_)`.
class RowFocus final : public ftxui::Node {
public:
    RowFocus(Element child, int row)
        : ftxui::Node(Elements{std::move(child)}), row_(row) {}

    void ComputeRequirement() override {
        ftxui::Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();
        requirement_.focused.enabled = true;
        requirement_.focused.node = this;
        requirement_.focused.box.x_min = 0;
        requirement_.focused.box.x_max = 0;
        requirement_.focused.box.y_min = row_;
        requirement_.focused.box.y_max = row_;
    }

    void SetBox(ftxui::Box box) override {
        ftxui::Node::SetBox(box);
        children_[0]->SetBox(box);
    }

private:
    int row_;
};

[[nodiscard]] ftxui::Decorator row_focus(int row) {
    return [row](Element child) {
        return std::make_shared<RowFocus>(std::move(child), row);
    };
}

// 60-D10: reports the rendered transcript viewport height (`y_max - y_min + 1`,
// the rendered row count, not FTXUI's internal `external_dimy`) during `SetBox`,
// which runs after `build_ui` returns.
class TranscriptViewportNode final : public ftxui::Node {
public:
    TranscriptViewportNode(Element child, TranscriptMetrics* out)
        : ftxui::Node(Elements{std::move(child)}), out_(out) {}

    void SetBox(ftxui::Box box) override {
        ftxui::Node::SetBox(box);
        if (out_ != nullptr) {
            out_->viewport_rows = box.y_max - box.y_min + 1;
        }
        children_[0]->SetBox(box);
    }

private:
    TranscriptMetrics* out_;
};

[[nodiscard]] Element wrap_viewport_metrics(Element child, TranscriptMetrics* out) {
    return std::make_shared<TranscriptViewportNode>(std::move(child), out);
}

// 60-D10 (Rev 6): reports the transcript's laid-out content height during
// `SetBox`, mirroring `TranscriptViewportNode`. The pre-layout
// `ComputeRequirement()` runs with FTXUI's default flexbox width
// (`flexbox.cpp` `asked_ = 6000`), so a `paragraph`/`hflow` that wraps to the
// pane measures short; this node sits inside the `yframe`, whose layout recomputes
// the requirement with the real pane width, so `requirement_.min_y` is the
// wrapped row count `Frame::SetBox` scrolls in.
class TranscriptContentNode final : public ftxui::Node {
public:
    TranscriptContentNode(Element child, TranscriptMetrics* out)
        : ftxui::Node(Elements{std::move(child)}), out_(out) {}

    void SetBox(ftxui::Box box) override {
        ftxui::Node::SetBox(box);
        if (out_ != nullptr) {
            // The final `ComputeRequirement()` (run with the flexbox width set by
            // the `yframe`) carries the wrapped height; the assigned box is the
            // frame's one-row-larger internal box, so `min_y` is the exact count.
            out_->content_rows = std::max(1, requirement_.min_y);
        }
        children_[0]->SetBox(box);
    }

private:
    TranscriptMetrics* out_;
};

[[nodiscard]] Element wrap_content_metrics(Element child, TranscriptMetrics* out) {
    return std::make_shared<TranscriptContentNode>(std::move(child), out);
}

Element spans_to_element(const StyledLine& line, const Theme& theme) {
    Elements cells;
    cells.reserve(line.size());
    for (const StyledSpan& span : line) {
        Element cell = paint(ftxui::text(span.text), span.color, theme);
        if (span.bold) {
            cell = cell | ftxui::bold;
        }
        cells.push_back(std::move(cell));
    }
    return ftxui::hbox(std::move(cells));
}

const char* state_glyph(AgentState state) {
    switch (state) {
        case AgentState::Idle:
            return "o";
        case AgentState::Thinking:
            return "*";
        case AgentState::CallingTool:
            return ">";
        case AgentState::WaitingForInput:
        case AgentState::WaitingForPermission:
            return "!";
        case AgentState::Cancelling:
            return "-";
        case AgentState::Error:
            return "x";
    }
    return "?";
}

const char* state_name(AgentState state) {
    switch (state) {
        case AgentState::Idle:
            return "idle";
        case AgentState::Thinking:
            return "thinking";
        case AgentState::CallingTool:
            return "calling tool";
        case AgentState::WaitingForInput:
            return "waiting for input";
        case AgentState::WaitingForPermission:
            return "waiting for permission";
        case AgentState::Cancelling:
            return "cancelling";
        case AgentState::Error:
            return "error";
    }
    return "unknown";
}

const char* daemon_status_glyph(DaemonStatus status) {
    switch (status) {
        case DaemonStatus::Connecting:
            return "~";
        case DaemonStatus::Attached:
            return "o";
        case DaemonStatus::Detached:
            return "-";
        case DaemonStatus::Dead:
            return "x";
        case DaemonStatus::Stopping:
            return "s";
        case DaemonStatus::NotRunning:
            return ".";
    }
    return "?";
}

const char* ownership_mark_name(OwnershipMark mark) {
    switch (mark) {
        case OwnershipMark::Owned:
            return "owned";
        case OwnershipMark::NotRunning:
            return "not running";
        case OwnershipMark::Stopping:
            return "stopping";
        case OwnershipMark::Unreachable:
            return "unreachable";
    }
    return "unknown";
}

std::string short_id(const SessionId& id) {
    return id.value.size() > 8 ? id.value.substr(0, 8) : id.value;
}

// src/cli/cli.cpp creates the `ymh run` automation session with this title.
// 19 §4.2 (RN6) deliberately excludes it from `is_placeholder_title` (auto-rename
// must not treat it as unnamed), but the UI must not show it as a name either.
constexpr std::string_view kAutomationSessionTitle = "headless";

bool is_display_placeholder_title(std::string_view title) {
    return is_placeholder_title(title) || title == kAutomationSessionTitle;
}

// 19 §4.2 (RN6): a placeholder title means the session has never been auto-named
// or manually renamed. Rows that identify a session show its short id instead of
// presenting the placeholder as if it were a name.
std::string session_row_title(const std::string& title, const SessionId& id) {
    return is_display_placeholder_title(title) ? short_id(id) : title;
}

bool looks_like_diff(const std::string& text) {
    return text.rfind("diff --git", 0) == 0 ||
           text.find("\ndiff --git") != std::string::npos ||
           text.rfind("@@ ", 0) == 0 || text.find("\n@@ ") != std::string::npos;
}

Element render_tool_entry(const ConversationEntry& entry, const ToolModel* tools,
                          bool expand_all_folds, const RenderContext& context) {
    const Theme& theme = context.theme;
    const ToolCallView* call = nullptr;
    if (tools != nullptr) {
        const std::size_t index = tools->find(entry.tool_call_id);
        if (index != kNoEntry) {
            call = &tools->calls[index];
        }
    }
    const bool expanded = expand_all_folds || (call != nullptr && call->expanded);
    Elements rows;

    const std::string& name =
        call != nullptr && !call->name.empty() ? call->name : entry.tool_name;
    const std::string summary =
        call != nullptr && !call->arguments.empty()
            ? summarize_tool_arguments(name, call->arguments)
            : std::string{};
    StyledLine header;
    if (call != nullptr && call->outcome != payload::ToolOutcome::Ok) {
        header.push_back({"✗ ", ftxui::Color::Red, false});
    }
    if (call != nullptr && call->outcome == payload::ToolOutcome::Denied) {
        header.push_back({"DENIED ", ftxui::Color::Red, true});
    }
    header.push_back({"▸ ", ftxui::Color::Yellow, false});
    header.push_back({name, theme.tool_name, true});
    if (!summary.empty()) {
        header.push_back({"  ", ftxui::Color{}, false});
        header.push_back({summary, theme.tool_args, false});
    }
    if (call != nullptr && call->truncated) {
        header.push_back({" [truncated]", ftxui::Color::GrayLight, false});
    }
    if (expanded) {
        rows.push_back(ftxui::hbox({spans_to_element(header, theme),
                                    ftxui::text(" (expanded)") | ftxui::dim}));
    } else {
        rows.push_back(spans_to_element(truncate_spans(header, context.content_width), theme));
    }
    if (call != nullptr && call->notice.has_value() && !call->notice->summary.empty()) {
        rows.push_back(ftxui::text("notice: " + call->notice->summary) | ftxui::dim);
    }
    if (!expanded) {
        return ftxui::vbox(std::move(rows));
    }
    if (call != nullptr && !call->arguments.empty()) {
        rows.push_back(ftxui::text("args: " + call->arguments) | ftxui::dim);
    }
    const std::string& text =
        call != nullptr && !call->output.empty() ? call->output : entry.text;
    if (!text.empty()) {
        if (looks_like_diff(text)) {
            rows.push_back(DiffRenderer{}.render(DiffModel::parse(text), context));
        } else {
            rows.push_back(ftxui::paragraph(text));
        }
    }
    return ftxui::vbox(std::move(rows));
}

// RB-17: single-character reasoning spinner. The frame index is supplied by the
// model; a non-streaming block shows the static bullet so the animation is only
// ever driven while text is actually arriving.
constexpr std::array<const char*, 8> kReasoningSpinnerFrames = {
    "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧",
};

// 63-D1/63-D6: the bottom status indicator is a pendulum comet (head `●`, tail
// `•`) sweeping right then left, distinct from the transcript's reasoning
// spinner; it reuses `model.spinner.frame` (63-D2) and shows only while active.
constexpr std::array<const char*, 8> kBottomActivityFrames = {
    "●···", "•●··", "·•●·", "··•●", "···●", "··●•", "·●•·", "●•··",
};

const char* reasoning_sign(const ConversationEntry& entry, std::size_t frame) {
    if (!entry.streaming) {
        return "•";
    }
    return kReasoningSpinnerFrames[frame % kReasoningSpinnerFrames.size()];
}

Element render_reasoning_entry(const ConversationEntry& entry, bool expand_all_folds,
                               const RenderContext& context) {
    const Theme& theme = context.theme;
    const std::string header =
        std::string(reasoning_sign(entry, context.spinner_frame)) + " Thinking";
    Elements rows;
    rows.push_back(ftxui::hbox({
        paint(ftxui::text(header), ftxui::Color::Magenta, theme),
        ftxui::text(expand_all_folds ? "  expanded" : "  ctrl+o to expand") | ftxui::dim,
    }));
    if (expand_all_folds) {
        const MarkdownRenderer markdown;
        rows.push_back(markdown.render(MarkdownBlock{entry.text}, context));
    }
    return ftxui::vbox(std::move(rows));
}

const char* context_form_label(ContextForm form) {
    switch (form) {
        case ContextForm::Instructions:
            return "instructions";
        case ContextForm::Catalog:
            return "catalog";
        case ContextForm::Snapshot:
            return "runtime context";
        case ContextForm::Notice:
            return "notice";
        case ContextForm::None:
        case ContextForm::Relay:
        case ContextForm::Recall:
            return "context";
    }
    return "context";
}

Element render_entry(const ConversationEntry& entry, const ToolModel* tools,
                     bool expand_all_folds, Presentation presentation,
                     const RenderContext& context) {
    const Theme& theme = context.theme;
    const MarkdownRenderer markdown;
    Elements rows;
    switch (entry.role) {
        case ConversationRole::User: {
            RenderContext user_context = context;
            user_context.indent = context.indent + 2;
            Element body = with_left_bar(
                markdown.render(MarkdownBlock{entry.text}, user_context), theme);
            rows.push_back(
                paint_bg(std::move(body), theme.user_block_background, theme));
            break;
        }
        case ConversationRole::Assistant:
            // A pure tool-call turn leaves the assistant message with no text.
            // Rendering that empty document emits one blank row (markdown
            // render_children falls back to text("")), stacking a second blank
            // on the Reasoning separator; skip it so the separator stays the
            // single blank line the transcript contract promises.
            if (!entry.text.empty()) {
                rows.push_back(markdown.render(MarkdownBlock{entry.text}, context));
            }
            break;
        case ConversationRole::Reasoning:
            return apply_presentation(
                render_reasoning_entry(entry, expand_all_folds, context), presentation,
                theme);
        case ConversationRole::Tool:
            return apply_presentation(
                render_tool_entry(entry, tools, expand_all_folds, context), presentation,
                theme);
        case ConversationRole::System:
            rows.push_back(ftxui::paragraph(entry.text) | ftxui::dim);
            break;
        case ConversationRole::Notice:
            return paint(ftxui::text(entry.text) | ftxui::bold, ftxui::Color::Yellow,
                         theme);
        case ConversationRole::TurnError: {
            rows.push_back(ftxui::text(""));   // turn-boundary separator (85-D6)
            // 85-D3/85-D5: read the attribution and compose the canonical label HERE.
            // entry.text is the bare message; the renderer owns the single label.
            const std::string turn_part =
                entry.turn.has_value() && *entry.turn != 0
                    ? "turn " + std::to_string(*entry.turn) + " "
                    : "turn ";
            rows.push_back(paint(ftxui::paragraph(turn_part + "failed: " + entry.text) |
                                     ftxui::bold,
                                 ftxui::Color::Red, theme));
            break;
        }
        case ConversationRole::Context: {
            const ContextForm form =
                entry.context.has_value() ? entry.context->form : ContextForm::None;
            std::string header = context_form_label(form);
            if (entry.source.has_value() && !entry.source->plugin.empty()) {
                header += " (" + entry.source->plugin + ")";
            }
            rows.push_back(ftxui::text(header) | ftxui::dim);
            if (!expand_all_folds) {
                break;
            }
            if (entry.context.has_value() && entry.context->form == ContextForm::Snapshot &&
                !entry.context->sections.empty()) {
                for (const ContextSnapshotSection& section : entry.context->sections) {
                    rows.push_back(ftxui::text(section.name) | ftxui::dim);
                    rows.push_back(ftxui::paragraph(section.text));
                }
            } else if (!entry.text.empty()) {
                rows.push_back(markdown.render(MarkdownBlock{entry.text}, context));
            }
            break;
        }
    }
    return apply_presentation(ftxui::vbox(std::move(rows)), presentation, theme);
}

Element render_conversation(const SessionUiState* active, const RenderContext& context,
                            TranscriptMetrics* out) {
    Elements rows;
    if (active == nullptr) {
        rows.push_back(ftxui::text("(no active session)") | ftxui::dim);
        return ftxui::vbox(std::move(rows));
    }
    const std::vector<ConversationEntry>& entries = active->conversation.entries;
    const bool turn_active = is_active_state(active->agent_state);
    // 77-D3: the optimistic open placeholder precedes the (already delivered)
    // transcript rows.
    if (active->opening.has_value()) {
        rows.push_back(ftxui::text("opening " + active->opening->title + "...") | ftxui::dim);
    }
    for (std::size_t index = 0; index < entries.size(); ++index) {
        rows.push_back(render_entry(entries[index], &active->tools,
                                    active->expand_all_folds,
                                    entry_presentation(entries, index, turn_active),
                                    context));
        if (entries[index].role == ConversationRole::Reasoning) {
            rows.push_back(ftxui::text(""));
        }
    }
    if (rows.empty()) {
        rows.push_back(ftxui::text("Type a message and press Enter. Ctrl+Q or /exit quits.") |
                       ftxui::dim);
    }
    Element content = ftxui::vbox(std::move(rows));
    content->ComputeRequirement();
    const int pre_layout = std::max(1, content->requirement().min_y);
    if (out != nullptr) {
        content = wrap_content_metrics(std::move(content), out);
    }
    // 60-D2 (Rev 6): the row space shared with `Frame::SetBox` is the laid-out
    // (wrapped) height, so the focus row is derived from the last true
    // measurement stored on the scroll model, not the pre-layout
    // `ComputeRequirement()` height that the default flexbox width under-counts.
    const int focus_content =
        active->scroll.content_rows > 0 ? active->scroll.content_rows : pre_layout;
    Element framed = std::move(content) | row_focus(active->scroll.focus_row(focus_content)) |
                     ftxui::yframe | ftxui::vscroll_indicator;
    return out != nullptr ? wrap_viewport_metrics(std::move(framed), out) : std::move(framed);
}

Element render_scroll_hint(const SessionUiState* active, const Theme& theme) {
    if (active == nullptr || active->scroll.following) {
        return ftxui::text("");
    }
    std::string label = active->scroll.unseen ? "new output below (Ctrl+End to follow)"
                                              : "scrolled (Ctrl+End to follow)";
    return paint(ftxui::text(label), ftxui::Color::Yellow, theme);
}

// 58-A8: the parent whose strip holds the viewed child's status.
[[nodiscard]] const SessionUiState* view_parent(const UiModel& model) {
    if (model.subagent_path.empty()) {
        return nullptr;
    }
    if (model.subagent_path.size() == 1) {
        const auto workspace = model.workspaces.find(model.activeWorkspaceId);
        return workspace == model.workspaces.end()
                   ? nullptr
                   : model.session(workspace->second.activeSessionId());
    }
    return model.session(model.subagent_path[model.subagent_path.size() - 2]);
}

// 58-A8: the deepest viewed child's status, from its parent's strip.
[[nodiscard]] std::optional<SubagentStatus> viewed_status(const UiModel& model) {
    if (model.subagent_path.empty()) {
        return std::nullopt;
    }
    const SessionId& child = model.subagent_path.back();
    const SessionUiState* parent = view_parent(model);
    if (parent == nullptr) {
        return std::nullopt;
    }
    for (const SubagentView& agent : parent->subagents.agents) {
        if (agent.id == child) {
            return agent.status;
        }
    }
    return std::nullopt;
}

// 58-A8: the status-line prefix (58-D4/D8). NOT policy data (MEDIUM-3).
[[nodiscard]] std::string subagent_status_prefix(const SessionId& id, SubagentStatus status) {
    return "subagent " + short_id(id) + " · " +
           (status == SubagentStatus::Running ? "running" : "finished");
}

Element render_subagents(const SessionUiState* active, const Theme& theme) {
    if (active == nullptr || active->subagents.agents.empty()) {
        return ftxui::text("");
    }
    Elements cells;
    cells.push_back(paint(ftxui::text("subagents:"), ftxui::Color::Magenta, theme));
    for (const SubagentView& agent : active->subagents.agents) {
        std::string label =
            " [" + short_id(agent.id) + " " + subagent_status_glyph(agent.status) + "]";
        if (!agent.summary.empty()) {
            std::string summary = agent.summary;
            if (summary.size() > 32) {
                summary.resize(32);
                summary += "...";
            }
            label += " " + summary;
        }
        cells.push_back(ftxui::text(label));
    }
    return ftxui::hbox(std::move(cells));
}

Element render_command_hints(const SessionUiState* active, const Theme& theme) {
    if (active == nullptr || active->command_hints.empty()) {
        return ftxui::text("");
    }
    const std::size_t count = active->command_hints.size();
    const std::size_t selected =
        active->command_hint_selected < count ? active->command_hint_selected : 0;
    Elements rows;
    rows.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const CommandHint& hint = active->command_hints[index];
        const bool on = index == selected;
        Element name = paint(ftxui::text("/" + hint.display),
                             on ? theme.completion_selected : ftxui::Color::Green, theme) |
                       ftxui::bold;
        rows.push_back(ftxui::hbox({
            ftxui::text(on ? "> " : "  "),
            std::move(name),
            ftxui::text(" - " + hint.description) | ftxui::dim,
        }));
    }
    return ftxui::vbox(std::move(rows));
}

Element render_mention_hints(const SessionUiState* active, const Theme& theme) {
    if (active == nullptr || active->mention_hints.empty() || active->mentions_dismissed) {
        return ftxui::text("");
    }
    const std::size_t count = active->mention_hints.size();
    const std::size_t selected =
        active->mention_hint_selected < count ? active->mention_hint_selected : 0;
    Elements rows;
    rows.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const MentionHint& hint = active->mention_hints[index];
        const bool         on   = index == selected;
        std::string        path = hint.path;
        if (hint.directory) {
            path.push_back('/');
        }
        Element name = paint(ftxui::text("@" + path), on ? theme.completion_selected
                                                         : ftxui::Color::Cyan,
                             theme) |
                       ftxui::bold;
        rows.push_back(ftxui::hbox({ftxui::text(on ? "> " : "  "), std::move(name)}));
    }
    return ftxui::vbox(std::move(rows));
}

// 59-D1: the composer wraps the draft across rows and grows up to
// `kComposerMaxRows`; past the cap a window slides to keep the caret row
// visible. The former single-line `hbox` clipped the tail off-screen.
// 62-D1: `max_rows` is the height the layout actually has left for the composer
// (<= kComposerMaxRows); it keeps the composer on-screen on a short terminal.
constexpr int kComposerMaxRows = 8;

// 64-D3: one blank row above and one below the draft (render_input); reserved
// out of the on-screen height budget so the composer cannot push the status off.
constexpr int kComposerPaddingRows = 2;

// 62-D2 (Rev 2): how long after the last composer edit the caret stays visible
// while the focused session animates. Long enough to cover continuous typing
// (well above the 50 ms repaint interval), short enough to hide the cursor again
// once the user stops and the spinner repaints.
constexpr std::chrono::milliseconds kComposerCaretGrace{700};

// 59-D3/59-D7: the single glyph-aware wrap. `widths` holds each glyph's
// display-cell width in draft order; the result maps glyph indices to visual
// rows and records each glyph's row and start column. `render_input` (59-D1)
// and `composer_move_cursor_vertical` (59-D7) share it so the caret row cannot
// drift between render and key handling (59-F7).
struct GlyphWrap {
    std::vector<std::vector<std::size_t>> row_glyphs;
    std::vector<int>                      glyph_row;
    std::vector<int>                      glyph_column;
};

GlyphWrap wrap_glyphs(const std::vector<int>& widths, int text_width) {
    GlyphWrap wrap;
    int       column = 0;
    for (std::size_t index = 0; index < widths.size(); ++index) {
        if (column > 0 && column + widths[index] > text_width) {
            wrap.row_glyphs.emplace_back();
            column = 0;
        }
        if (wrap.row_glyphs.empty()) {
            wrap.row_glyphs.emplace_back();
        }
        wrap.glyph_row.push_back(static_cast<int>(wrap.row_glyphs.size()) - 1);
        wrap.glyph_column.push_back(column);
        wrap.row_glyphs.back().push_back(index);
        column += widths[index];
    }
    if (wrap.row_glyphs.empty()) {
        wrap.row_glyphs.emplace_back();
    }
    return wrap;
}

Element render_input(const UiModel& model, const Theme& theme, int terminal_width,
                     int max_rows, bool hide_caret, bool pad) {
    if (!model.subagent_path.empty()) {
        const std::string hint = "(viewing subagent " + short_id(model.subagent_path.back()) +
                                 " — Ctrl+T children · Esc return)";
        Element line = with_left_bar(ftxui::text(hint) | ftxui::dim, theme);
        return paint_bg(std::move(line), theme.user_block_background, theme);
    }
    const SessionUiState* active = nullptr;
    const auto workspace = model.workspaces.find(model.activeWorkspaceId);
    if (workspace != model.workspaces.end()) {
        const auto session = model.sessions.find(workspace->second.activeSessionId());
        if (session != model.sessions.end()) {
            active = &session->second;
        }
    }
    // 49-D1: the empty screen has no workspace/session; the draft is held in the
    // zero-workspace composer so the prompt box stays typeable.
    if (active == nullptr && model.workspaces.empty()) {
        active = &model.pendingComposer;
    }
    std::string draft = active == nullptr ? std::string{} : active->input.draft;
    const std::size_t raw_cursor = active == nullptr ? 0 : active->input.cursor;
    const std::size_t cursor = glyph_floor(draft, raw_cursor);
    const std::string before = draft.substr(0, cursor);
    const std::string at =
        cursor < draft.size() ? std::string(glyph_at(draft, cursor)) : std::string(" ");
    const std::string after =
        cursor < draft.size() ? draft.substr(cursor + glyph_len(draft, cursor))
                              : std::string{};

    // 59-D3/59-I6: wrap on glyph boundaries, measured in display cells. The
    // composer's child box loses 2 cells to the left bar and 2 to the row
    // prefix, so the draft gets `terminal_width - kComposerTextInset` cells.
    const int text_width = std::max(1, terminal_width - kComposerTextInset);
    std::vector<std::string> glyphs;
    std::vector<int>         glyph_widths;
    std::size_t              caret_glyph = 0;
    for (const std::string* part : {&before, &at, &after}) {
        if (part == &at) {
            caret_glyph = glyphs.size();
        }
        for (std::size_t index = 0; index < part->size();) {
            const std::size_t length = glyph_len(*part, index);
            glyphs.push_back(part->substr(index, length));
            glyph_widths.push_back(ftxui::string_width(glyphs.back()));
            index += length;
        }
    }

    const GlyphWrap                              wrap       = wrap_glyphs(glyph_widths, text_width);
    const std::vector<std::vector<std::size_t>>& row_glyphs = wrap.row_glyphs;
    const std::size_t caret_row = static_cast<std::size_t>(wrap.glyph_row[caret_glyph]);

    // 59-I4/62-I1: cap the height; slide the window so the caret row stays
    // visible. `max_rows` is the on-screen budget, already <= kComposerMaxRows.
    const std::size_t window = static_cast<std::size_t>(std::max(1, max_rows));
    std::size_t first_row = 0;
    if (row_glyphs.size() > window) {
        first_row = caret_row > window - 1 ? caret_row - window + 1 : 0;
        first_row = std::min(first_row, row_glyphs.size() - window);
    }
    const std::size_t last_row = std::min(row_glyphs.size(), first_row + window);

    // 62-D2: while a turn animates, FTXUI repaints the whole screen each frame;
    // a visible hardware cursor would traverse it. Hide it until the turn ends.
    const ftxui::Screen::Cursor::Shape caret_shape =
        hide_caret ? ftxui::Screen::Cursor::Shape::Hidden
                   : ftxui::Screen::Cursor::Shape::Bar;

    // Re-split each visible row's glyphs into text runs around the caret anchor.
    std::vector<Elements> visible_cells;
    visible_cells.reserve(last_row - first_row);
    for (std::size_t row = first_row; row < last_row; ++row) {
        Elements cells;
        cells.push_back(row == 0
                            ? paint(ftxui::text("> "), ftxui::Color::Green, theme) | ftxui::bold
                            : ftxui::text("  "));
        std::string run;
        for (const std::size_t index : row_glyphs[row]) {
            if (index == caret_glyph) {
                if (!run.empty()) {
                    cells.push_back(ftxui::text(run));
                    run.clear();
                }
                cells.push_back(caret_anchor(ftxui::text(glyphs[index]), caret_shape));
            } else {
                run += glyphs[index];
            }
        }
        if (!run.empty()) {
            cells.push_back(ftxui::text(run));
        }
        visible_cells.push_back(std::move(cells));
    }
    if (active != nullptr && active->esc_arm == EscArm::Armed) {
        visible_cells.back().push_back(
            ftxui::text("  - one more <Esc> to interrupt") | ftxui::dim);
    }

    Elements rendered;
    rendered.reserve(visible_cells.size() +
                     static_cast<std::size_t>(pad ? kComposerPaddingRows : 0));
    // 64-D3: one blank row above and one below the draft, inside the composer
    // block so the gutter and tint span the padding too. `pad` is false only on
    // a terminal too short to keep the status bar on-screen (64-D3/L3).
    if (pad) {
        rendered.push_back(ftxui::hbox({ftxui::text(" ")}));
    }
    for (Elements& cells : visible_cells) {
        rendered.push_back(ftxui::hbox(std::move(cells)));
    }
    if (pad) {
        rendered.push_back(ftxui::hbox({ftxui::text(" ")}));
    }
    // 51-D2.3: the composer carries the same gutter + tint as the transcript;
    // 59-I7: the gutter spans every wrapped row.
    Element line = with_left_bar(ftxui::vbox(std::move(rendered)), theme);
    return paint_bg(std::move(line), theme.user_block_background, theme);
}

std::string format_percent(std::uint64_t tokens, std::uint64_t window);

std::string ellipsize_text(const std::string& text, int max_width) {
    if (ftxui::string_width(text) <= max_width) {
        return text;
    }
    if (max_width <= 0) {
        return {};
    }
    const int   target = max_width - 1;
    std::string out;
    int         width = 0;
    std::size_t index = 0;
    while (index < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        std::size_t         length = 1;
        if ((lead & 0xE0) == 0xC0) {
            length = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            length = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            length = 4;
        }
        if (index + length > text.size()) {
            length = 1;
        }
        const std::string glyph       = text.substr(index, length);
        const int         glyph_width = ftxui::string_width(glyph);
        if (width + glyph_width > target) {
            break;
        }
        out += glyph;
        width += glyph_width;
        index += length;
    }
    out += "…";
    return out;
}

std::string format_tps(double tps) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.1f tps", tps);
    return buffer;
}

constexpr int kContextCells = 10;

int context_filled_cells(std::uint64_t used, std::uint64_t window) {
    if (window == 0) {
        return 0;
    }
    std::uint64_t filled = (used * 10) / window;
    if (filled > static_cast<std::uint64_t>(kContextCells)) {
        filled = static_cast<std::uint64_t>(kContextCells);
    }
    int cells = static_cast<int>(filled);
    if (used > 0 && cells == 0) {
        cells = 1;
    }
    return cells;
}

Element render_context_bar(std::uint64_t used, std::uint64_t window, const Theme& theme) {
    const int filled = context_filled_cells(used, window);
    ftxui::Color fill = ftxui::Color::Green;
    if (window > 0) {
        const double percent = static_cast<double>(used) * 100.0 / static_cast<double>(window);
        if (percent >= 95.0) {
            fill = ftxui::Color::Red;
        } else if (percent >= 80.0) {
            fill = ftxui::Color::Yellow;
        }
    }
    Elements cells;
    cells.reserve(kContextCells);
    for (int index = 0; index < kContextCells; ++index) {
        if (index < filled) {
            cells.push_back(paint(ftxui::text("█"), fill, theme));
        } else {
            cells.push_back(paint(ftxui::text("░"), ftxui::Color::GrayDark, theme));
        }
    }
    return ftxui::hbox(std::move(cells));
}

// 69-D11: `ftxui::text()` drops an embedded '\n' and concatenates the segments
// on one row, so a multi-line notice (a daemon startup failure) is stacked
// explicitly; the caller's chrome budget reserves the extra rows.
Element render_notice_block(const std::string& notice) {
    if (notice.find('\n') == std::string::npos) {
        return ftxui::text(notice);
    }
    Elements    rows;
    std::size_t start = 0;
    while (true) {
        const std::size_t end = notice.find('\n', start);
        rows.push_back(ftxui::text(notice.substr(
            start, end == std::string::npos ? std::string::npos : end - start)));
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return ftxui::vbox(std::move(rows));
}

Element render_status(const UiModel& model, const SessionUiState* active, const Theme& theme,
                      int width) {
    const AggregateStatus& counts = model.aggregate.current;
    const std::string right = std::to_string(counts.activeCount) + " active · " +
                              std::to_string(counts.waitingCount) + " waiting";
    Element aggregate = ftxui::text(right);
    if (theme.color && model.aggregate.flash.isFlashing()) {
        aggregate = aggregate | ftxui::inverted;
    }
    const std::string notice =
        model.notices.empty() ? std::string{} : model.notices.back().text;
    if (active == nullptr) {
        // The global notice ring is workspace-independent (22-A8): it must stay
        // visible even with no active session (25 review M2).
        if (notice.empty()) {
            int fallback_avail = width - ftxui::string_width(right) - 1;
            if (fallback_avail < 1) {
                fallback_avail = 1;
            }
            const auto fit = [&](std::string text) {
                return ftxui::string_width(text) > fallback_avail
                           ? ellipsize_text(text, fallback_avail)
                           : text;
            };
            if (model.workspaces.empty()) {
                // 49-D2/53-D3: the 53-F1 fallback keeps the empty-screen prompt
                // and appends the resolved model.
                std::string left = "no workspace attached — type a prompt to start";
                if (!model.resolved_model.empty()) {
                    left += " · " + model.resolved_model;
                }
                return ftxui::hbox(
                    {ftxui::text(fit(std::move(left))) | ftxui::dim, ftxui::filler(), aggregate});
            }
            // 53-D3: a workspace attached without a session renders the resolved
            // model beside the mode.
            std::string left = "build";
            if (!model.resolved_model.empty()) {
                left += " · " + model.resolved_model;
            }
            left += " · no session";
            return ftxui::hbox({ftxui::text(fit(std::move(left))), ftxui::filler(), aggregate});
        }
        return ftxui::hbox({render_notice_block(notice), ftxui::filler(), aggregate});
    }

    const StatusModel& status = active->status;
    constexpr int kSeparatorWidth = 3;    // " · "
    constexpr int kActivitySlotWidth = 5; // 4-cell frame + 1 space (64-D2)
    int avail = width - ftxui::string_width(right) - 1;
    // 64-D2: the activity slot and its separator always precede the first left
    // segment, so reserve them before fitting the rest; otherwise the line
    // overflows and the right aggregate is clipped.
    avail -= kActivitySlotWidth + kSeparatorWidth;
    if (avail < 1) {
        avail = 1;
    }

    std::string subagent_prefix;
    if (!model.subagent_path.empty()) {
        if (const auto status_of_child = viewed_status(model); status_of_child.has_value()) {
            subagent_prefix =
                subagent_status_prefix(model.subagent_path.back(), *status_of_child);
        }
    }

    const PermissionMode permission_mode =
        permission_mode_from(status.plan_active, status.sandbox_mode);
    std::string mode{permission_mode_name(permission_mode)};
    if (ftxui::string_width(mode) > avail) {
        mode = ellipsize_text(mode, avail);
    }
    int used = ftxui::string_width(mode);
    if (!subagent_prefix.empty()) {
        if (ftxui::string_width(subagent_prefix) > avail) {
            subagent_prefix = ellipsize_text(subagent_prefix, avail);
        }
        used += ftxui::string_width(subagent_prefix) + kSeparatorWidth;
    }

    std::string model_name;
    if (!status.model.empty()) {
        const int remaining = avail - used - kSeparatorWidth;
        if (remaining >= 4) {
            model_name = ftxui::string_width(status.model) > remaining
                             ? ellipsize_text(status.model, remaining)
                             : status.model;
            used += kSeparatorWidth + ftxui::string_width(model_name);
        }
    }

    const std::string counters = "↑" + std::to_string(status.input_tokens) + " ↓" +
                                 std::to_string(status.output_tokens) + " ⚡" +
                                 std::to_string(status.cached_tokens);
    const std::string percent =
        format_percent(status.context_used_tokens, status.context_window_tokens);
    const int context_width = 1 + kContextCells + 2 + ftxui::string_width(percent);
    const std::string tps =
        status.tps.has_value() ? format_tps(*status.tps) : std::string{"— tps"};
    const std::string state = status.agent_state == AgentState::Idle
                                  ? std::string{}
                                  : std::string{state_name(status.agent_state)};
    const std::string agent_seg =
        status.agent.empty() ? std::string{} : "agent:" + status.agent;
    const std::string pending_seg = status.pending_agent.empty()
                                        ? std::string{}
                                        : "agent(next):" + status.pending_agent;

    // Inclusion priority is counters > context > note > notice > tps > state
    // (25-D1 step 4); a strict prefix, so a lower-priority segment is never
    // included after a higher-priority one failed (25 review M1).
    bool prefix_ok = true;
    const auto fits = [&](int text_width) {
        return used + kSeparatorWidth + text_width <= avail;
    };
    const auto try_include = [&](int text_width) {
        if (!prefix_ok || !fits(text_width)) {
            prefix_ok = false;
            return false;
        }
        used += kSeparatorWidth + text_width;
        return true;
    };

    const bool include_counters = try_include(ftxui::string_width(counters));
    const bool include_context  = try_include(context_width);
    const bool include_note =
        !status.note.empty() && try_include(ftxui::string_width(status.note));
    const bool notice_is_block = notice.find('\n') != std::string::npos;
    const bool include_notice =
        !notice_is_block && !notice.empty() && try_include(ftxui::string_width(notice));
    const bool include_tps    = try_include(ftxui::string_width(tps));
    const bool include_state =
        !state.empty() && try_include(ftxui::string_width(state));
    const bool include_agent =
        !agent_seg.empty() && try_include(ftxui::string_width(agent_seg));
    const bool include_pending =
        !pending_seg.empty() && try_include(ftxui::string_width(pending_seg));

    Elements left_cells;
    const auto append_segment = [&](Element element) {
        if (!left_cells.empty()) {
            left_cells.push_back(ftxui::text(" · "));
        }
        left_cells.push_back(std::move(element));
    };
    if (model.active_session_working()) {
        left_cells.push_back(ftxui::text(
            std::string(kBottomActivityFrames[model.spinner.frame %
                                              kBottomActivityFrames.size()]) +
            " "));
    } else {
        // 64-D2: reserve the comet's 5-cell slot (4-cell frame + 1 space) even
        // while idle, so the rest of the status line sits at a constant column
        // and never shifts when the animation appears.
        left_cells.push_back(ftxui::text("     "));
    }
    if (!subagent_prefix.empty()) {
        append_segment(ftxui::text(subagent_prefix));
    }
    if (permission_mode == PermissionMode::Plan) {
        append_segment(paint(ftxui::text(mode), ftxui::Color::Yellow, theme));
    } else if (permission_mode == PermissionMode::ReadOnly) {
        append_segment(paint(ftxui::text(mode), ftxui::Color::Cyan, theme));
    } else if (permission_mode == PermissionMode::DangerFullAccess) {
        append_segment(paint(ftxui::text(mode), ftxui::Color::Red, theme) | ftxui::bold);
    } else {
        append_segment(ftxui::text(mode));
    }
    if (include_state) {
        append_segment(ftxui::text(state));
    }
    if (include_agent) {
        append_segment(ftxui::text(agent_seg));
    }
    if (include_pending) {
        append_segment(ftxui::text(pending_seg));
    }
    if (!model_name.empty()) {
        append_segment(ftxui::text(model_name));
    }
    if (include_counters) {
        append_segment(ftxui::text(counters));
    }
    if (include_tps) {
        append_segment(ftxui::text(tps));
    }
    if (include_context) {
        append_segment(ftxui::hbox({ftxui::text("["),
                                    render_context_bar(status.context_used_tokens,
                                                       status.context_window_tokens, theme),
                                    ftxui::text("] " + percent)}));
    }
    if (include_note) {
        append_segment(ftxui::text(status.note));
    }
    if (include_notice) {
        append_segment(ftxui::text(notice));
    }

    Element status_line =
        ftxui::hbox({ftxui::hbox(std::move(left_cells)), ftxui::filler(), aggregate});
    if (notice_is_block) {
        return ftxui::vbox({std::move(status_line), render_notice_block(notice)});
    }
    return status_line;
}

std::string always_label(std::string_view tool) {
    if (tool == "shell" || tool == "terminal") {
        return "Always allow (exact command)";
    }
    if (tool_has_path_dimension(tool)) {
        return "Always allow (all in-root paths)";
    }
    return "Always allow (this tool)";
}

Element render_dialog(const UiModel& model, const Theme& theme) {
    constexpr int kMaxPlanPreviewRows = 12;
    const PermissionDialogModel& dialog = model.dialog;
    Elements rows;
    rows.push_back(ftxui::text("Permission required") | ftxui::bold);
    rows.push_back(ftxui::separator());
    rows.push_back(ftxui::text("tool: " + dialog.tool));
    if (!dialog.summary.empty()) {
        Element preview = ftxui::paragraph(dialog.summary) | ftxui::dim;
        if (dialog.force_ask) {
            preview = preview | ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN,
                                            kMaxPlanPreviewRows) |
                      ftxui::frame;
        }
        rows.push_back(std::move(preview));
    }
    rows.push_back(ftxui::separator());
    if (dialog.force_ask) {
        const std::string options[] = {"Allow once", "Deny"};
        for (int index = 0; index < 2; ++index) {
            Element row = ftxui::text(options[index]);
            if (index == dialog.selected) {
                row = row | ftxui::inverted;
            }
            rows.push_back(row);
        }
    } else {
        std::vector<std::string> options = {
            "Allow once",
            "Allow for session",
            always_label(dialog.tool),
        };
        const bool offer_add_root = dialog.add_root.has_value();
        if (offer_add_root) {
            options.push_back("Allow and add directory: " + *dialog.add_root);
        }
        options.push_back("Deny");
        for (int index = 0; index < static_cast<int>(options.size()); ++index) {
            Element row = ftxui::text(options[static_cast<std::size_t>(index)]);
            if (index == dialog.selected) {
                row = row | ftxui::inverted;
            }
            rows.push_back(row);
        }
    }
    rows.push_back(ftxui::text("↑/↓ select · Enter confirm · Esc cancel") | ftxui::dim);
    rows.push_back(
        ftxui::text(dialog.force_ask
                        ? "[O] allow once | [D] deny"
                        : (dialog.add_root.has_value()
                               ? "[A] always | [O] once | [S] session | [R] add dir | [D] deny"
                               : "[A] always | [O] once | [S] session | [D] deny")) |
        ftxui::dim);
    (void)theme;
    return ftxui::window(ftxui::text("permission"), ftxui::vbox(std::move(rows))) |
           ftxui::clear_under | ftxui::center;
}

Element render_exit_confirm(const UiModel& model, const Theme& theme) {
    const ExitConfirmState& confirm = model.exitConfirm;
    Elements rows;
    const std::size_t count = confirm.orphaning.size();
    rows.push_back(ftxui::text("Exiting will terminate " + std::to_string(count) +
                               (count == 1 ? " workspace daemon:" : " workspace daemons:")));
    for (const WorkspaceId& workspace : confirm.orphaning) {
        std::string title = workspace.value;
        const auto it = model.workspaces.find(workspace);
        if (it != model.workspaces.end() && !it->second.title.empty()) {
            title = it->second.title;
        }
        rows.push_back(ftxui::text("  • " + title));
    }
    rows.push_back(ftxui::text(std::to_string(confirm.sessions) + " session" +
                               (confirm.sessions == 1 ? "" : "s") + " · " +
                               std::to_string(confirm.running) + " running") |
                   ftxui::dim);
    rows.push_back(ftxui::separator());
    rows.push_back(ftxui::paragraph("In-flight turns will be cancelled. Sessions are "
                                    "saved; the daemons restart automatically the next "
                                    "time you use them.") |
                   ftxui::dim);
    rows.push_back(ftxui::separator());
    const char* options[] = {"[ Terminate and exit ]", "[ Cancel ]"};
    for (int index = 0; index < 2; ++index) {
        Element row = ftxui::text(options[index]);
        if (index == confirm.selected) {
            row = row | ftxui::inverted;
        }
        rows.push_back(row);
    }
    rows.push_back(ftxui::text("↑/↓ select · Enter confirm · y terminate · n cancel · "
                               "Esc cancel") |
                   ftxui::dim);
    (void)theme;
    return ftxui::window(ftxui::text("Exiting"), ftxui::vbox(std::move(rows))) |
           ftxui::clear_under | ftxui::center;
}

std::string relative_age_label(std::int64_t delta_ms) {
    const std::int64_t clamped = delta_ms < 0 ? 0 : delta_ms;
    const std::int64_t seconds = clamped / 1000;
    if (seconds < 60) {
        return std::to_string(seconds) + "s";
    }
    const std::int64_t minutes = seconds / 60;
    if (minutes < 60) {
        return std::to_string(minutes) + "m";
    }
    const std::int64_t hours = minutes / 60;
    if (hours < 24) {
        return std::to_string(hours) + "h";
    }
    return std::to_string(hours / 24) + "d";
}

std::string history_note_leaf(const std::string& note) {
    if (note == "no sessions" || note == "no sessions.db") {
        return "(no stored sessions)";
    }
    if (note.rfind("unavailable", 0) == 0) {
        return "(unavailable)";
    }
    return "(" + note + ")";
}

std::string history_session_leaf(const SessionNode& session, const UiModel& model) {
    std::string body = session_row_title(session.title, session.id);
    if (!session.kind.empty()) {
        body += " · " + session.kind;
    }
    if (!session.model.empty()) {
        body += " · " + session.model;
    }
    if (model.catalog.nowMs > 0) {
        body += " · " + relative_age_label(model.catalog.nowMs - session.updatedAt);
    }
    if (session.parent.has_value()) {
        body += " · fork←" + short_id(*session.parent);
    }
    return body;
}

// 57-D3: the pinned width of the inline delete-confirmation badge
// (`press Ctrl+d again to confirm`). `ftxui::string_width` is a runtime function,
// so these are runtime `const int`s, not `constexpr`.
const int kDeleteBadgeWidth = 29;
const int kDeleteSuffixReserve = 17;  // string_width(" (99999 sessions)")
// 5 == string_width("    ["); the two 1s are the badge's surrounding spaces.
const int kDeleteBadgeReserve = 5 + 1 + kDeleteBadgeWidth + 1 + kDeleteSuffixReserve;

// 57-D3/57-I18: the inline confirmation badge. Never ellipsized; obeys the
// colour gate (Red/White with colour, inverted|bold without) and is never passed
// through the row highlight, so its explicit fg/bg survives.
Element delete_confirm_badge(const Theme& theme) {
    Element badge = ftxui::text("press Ctrl+d again to confirm");
    if (theme.color) {
        return badge | ftxui::bgcolor(ftxui::Color::Red) | ftxui::color(ftxui::Color::White) |
               ftxui::bold;
    }
    return badge | ftxui::inverted | ftxui::bold;
}

Element stop_daemon_confirm_badge(const Theme& theme) {
    Element badge = ftxui::text("press Ctrl+d again to stop daemon");
    if (theme.color) {
        return badge | ftxui::bgcolor(ftxui::Color::Red) | ftxui::color(ftxui::Color::White) |
               ftxui::bold;
    }
    return badge | ftxui::inverted | ftxui::bold;
}

// 57-D3: build the armed target's one-line row as an hbox of
// { name_element, text(" "), badge [, text(" "), dim(suffix)] }. The caller
// builds the already-ellipsized `name_element`; the badge is a separate child so
// the row highlight (applied to `name_element` only) never reverse-videos it.
Element with_delete_confirm(Element name_element, std::string suffix, const Theme& theme) {
    Elements cells;
    cells.push_back(std::move(name_element));
    cells.push_back(ftxui::text(" "));
    cells.push_back(delete_confirm_badge(theme));
    if (!suffix.empty()) {
        cells.push_back(ftxui::text(" "));
        cells.push_back(ftxui::text(std::move(suffix)) | ftxui::dim);
    }
    return ftxui::hbox(std::move(cells));
}

enum class SwitcherRowKind { Leaf, Note, Separator, Footer };

// 57-D3: the exact per-node inputs the renderer reads. A Leaf row sets at most
// one of `workspace`/`session`; Note/Separator/Footer rows leave all five
// unset/false. `text` is the pre-ellipsize string.
struct SwitcherRow {
    std::string                text;
    SwitcherRowKind            kind = SwitcherRowKind::Note;
    std::optional<WorkspaceId> workspace;
    std::optional<SessionId>   session;
    bool                       cursor    = false;
    bool                       attention = false;
    bool                       from_disk = false;
};

// 57-D3: the single source of truth for the popup's disarmed rows. Both the
// renderer and `switcher_content_width` consume this vector, so row order and
// per-row styling cannot drift. Separator rows carry an empty text; the footer
// is the row with kind == Footer. The window title row is a renderer prelude.
std::vector<SwitcherRow> switcher_disarmed_rows(const UiModel& model) {
    const SwitcherOverlayModel& switcher = model.switcher;
    const SwitcherSourcePolicy& policy = switcher_policy(switcher.source);
    const bool history = policy.r_refreshes;   // the catalog-backed source
    std::vector<SwitcherRow> rows;
    if (switcher.filter.has_value()) {
        SwitcherRow search;
        search.kind = SwitcherRowKind::Note;
        search.text = "search: " + *switcher.filter +
                      (switcher.filter->empty() ? std::string{"_"} : std::string{});
        rows.push_back(std::move(search));
    }
    if (switcher.workspaces.empty()) {
        SwitcherRow empty;
        if (history && !model.catalog.loaded) {
            empty.text = "loading stored sessions…";
        } else if (switcher.filter.has_value()) {
            empty.text = history ? "(no matching stored sessions)"
                                 : "(no matching live sessions)";
        } else {
            empty.text = policy.empty_state;
        }
        rows.push_back(std::move(empty));
    }
    for (const WorkspaceNode& workspace : switcher.workspaces) {
        const bool on_workspace = switcher.cursor.workspace == workspace.id &&
                                  !switcher.cursor.session.has_value();
        const bool collapsed = switcher.collapsed.find(workspace.id) != switcher.collapsed.end();
        const std::string title =
            workspace.title.empty() ? workspace.id.value : workspace.title;
        SwitcherRow row;
        row.kind = SwitcherRowKind::Leaf;
        row.workspace = workspace.id;
        row.cursor = on_workspace;
        if (history) {
            const std::string tail = workspace.historyOnly
                                         ? std::string("· [history]")
                                         : std::string(daemon_status_glyph(workspace.status)) +
                                               " [owned]";
            row.text = std::string(collapsed ? "+ " : "- ") + title + "  " + tail;
        } else {
            row.text = std::string(collapsed ? "+ " : "- ") + title + "  " +
                       daemon_status_glyph(workspace.status) + " [" +
                       ownership_mark_name(workspace.mark) + "]";
        }
        rows.push_back(std::move(row));
        if (collapsed) {
            continue;
        }
        if (workspace.sessions.empty()) {
            SwitcherRow leaf;
            if (!history && workspace.catalog_pending) {
                leaf.text = "    (loading live sessions…)";
            } else if (workspace.note.has_value()) {
                leaf.text = "    " + history_note_leaf(*workspace.note);
            } else if (workspace.sessions_hidden_by_focus) {
                leaf.text = "    (current session hidden)";
            } else if (policy.enter == SwitcherEnter::EnterChild) {
                // 58-G4: the Subagents picker's synthetic node has no children
                // exactly when the whole picker is empty.
                leaf.text = "    " + std::string(policy.empty_state);
            } else if (history) {
                leaf.text = "    (no stored sessions)";
            } else {
                leaf.text = "    (no live sessions)";
            }
            rows.push_back(std::move(leaf));
            continue;
        }
        for (const SessionNode& session : workspace.sessions) {
            const bool on_session = switcher.cursor.workspace == workspace.id &&
                                    switcher.cursor.session.has_value() &&
                                    *switcher.cursor.session == session.id;
            SwitcherRow leaf;
            leaf.kind = SwitcherRowKind::Leaf;
            leaf.workspace = workspace.id;
            leaf.session = session.id;
            leaf.cursor = on_session;
            leaf.attention = session.attention;
            leaf.from_disk = session.fromDisk;
            if (session.fromDisk) {
                leaf.text = "    [" + history_session_leaf(session, model) + "]";
            } else {
                const std::string leaf_title = session_row_title(session.title, session.id);
                std::string text = "    [" + leaf_title + " " + state_glyph(session.state);
                if (session.attention) {
                    text += "!";
                }
                text += "]";
                leaf.text = std::move(text);
            }
            rows.push_back(std::move(leaf));
        }
    }
    SwitcherRow separator;
    separator.kind = SwitcherRowKind::Separator;
    rows.push_back(std::move(separator));
    SwitcherRow footer;
    footer.kind = SwitcherRowKind::Footer;
    std::string footer_text(policy.footer);
    if (history && !model.catalog.complete) {
        constexpr std::string_view kStored = "stored sessions";
        if (footer_text.rfind(kStored, 0) == 0) {
            footer_text.insert(kStored.size(), " · partial");
        }
    }
    footer.text = std::move(footer_text);
    rows.push_back(std::move(footer));
    return rows;
}

// 57-D3/57-I16: the pinned window CONTENT width, computed once from the disarmed
// rows plus the fixed, state-independent `kDeleteBadgeReserve`, then clamped for
// the 2 border columns. Applied to the content inside the window so the window
// auto-sizes to total `w + 2`.
int switcher_content_width(const UiModel& model, int available_width) {
    int computed = kDeleteBadgeReserve;
    for (const SwitcherRow& row : switcher_disarmed_rows(model)) {
        computed = std::max(computed, ftxui::string_width(row.text));
    }
    return std::max(0, std::min(computed, available_width - 2));
}

const WorkspaceNode* find_workspace_node(const SwitcherOverlayModel& switcher,
                                         const WorkspaceId& id) {
    for (const WorkspaceNode& node : switcher.workspaces) {
        if (node.id == id) {
            return &node;
        }
    }
    return nullptr;
}

const SessionNode* find_session_node(const SwitcherOverlayModel& switcher,
                                     const WorkspaceId& workspace, const SessionId& session) {
    const WorkspaceNode* node = find_workspace_node(switcher, workspace);
    if (node == nullptr) {
        return nullptr;
    }
    for (const SessionNode& candidate : node->sessions) {
        if (candidate.id == session) {
            return &candidate;
        }
    }
    return nullptr;
}

// 57-D3/57-I20: the armed target's row. The name is ellipsized to its budget;
// the fixed prefix and the badge are never ellipsized, so the badge stays fully
// visible for `w >= string_width(fixed_prefix) + 1 + kDeleteBadgeWidth`.
Element render_armed_row(const UiModel& model, const SwitcherRow& row, const Theme& theme,
                         int w) {
    const SwitcherOverlayModel& switcher = model.switcher;
    const WorkspaceId workspace = row.workspace.value_or(WorkspaceId{});
    if (row.session.has_value()) {
        const std::string fixed_prefix = "    [";
        const SessionNode* node = find_session_node(switcher, workspace, *row.session);
        const std::string name =
            node != nullptr ? session_row_title(node->title, node->id) : std::string{};
        const int budget = w - (ftxui::string_width(fixed_prefix) + 1 + kDeleteBadgeWidth);
        Element name_element =
            ftxui::text(fixed_prefix + ellipsize_text(name, budget)) | ftxui::inverted;
        return with_delete_confirm(std::move(name_element), std::string{}, theme);
    }
    const bool collapsed = switcher.collapsed.find(workspace) != switcher.collapsed.end();
    const std::string fixed_prefix = collapsed ? "+ " : "- ";
    const WorkspaceNode* node = find_workspace_node(switcher, workspace);
    const std::string name =
        node != nullptr ? (node->title.empty() ? node->id.value : node->title) : std::string{};
    const std::string raw_suffix =
        "(" + std::to_string(switcher.delete_target_session_count) + " sessions)";
    const std::string suffix_full = ellipsize_text(raw_suffix, kDeleteSuffixReserve);
    const int base = ftxui::string_width(fixed_prefix) + 1 + kDeleteBadgeWidth + 1;
    int name_budget = 0;
    std::string suffix;
    if (w >= base + kDeleteSuffixReserve) {
        name_budget = w - base - kDeleteSuffixReserve;
        suffix = suffix_full;
    } else {
        suffix = ellipsize_text(suffix_full, w - base);
    }
    Element name_element =
        paint(ftxui::text(fixed_prefix + ellipsize_text(name, name_budget)), ftxui::Color::Cyan,
              theme) |
        ftxui::bold;
    return with_delete_confirm(std::move(name_element), std::move(suffix), theme);
}

bool is_armed_row(const SwitcherOverlayModel& switcher, const SwitcherRow& row) {
    if (switcher.delete_arm != EscArm::Armed || !switcher.delete_target.has_value()) {
        return false;
    }
    const SwitcherCursor& target = *switcher.delete_target;
    if (target.session.has_value()) {
        return row.session.has_value() && row.workspace == target.workspace &&
               *row.session == *target.session;
    }
    return !row.session.has_value() && row.workspace.has_value() &&
           *row.workspace == target.workspace;
}

Element render_switcher(const UiModel& model, const Theme& theme, int available_width) {
    const SwitcherOverlayModel& switcher = model.switcher;
    const SwitcherSourcePolicy& policy = switcher_policy(switcher.source);
    const int w = switcher_content_width(model, available_width);
    Elements elements;
    elements.push_back(ftxui::text(std::string(policy.heading)) | ftxui::bold);
    elements.push_back(ftxui::separator());
    for (const SwitcherRow& row : switcher_disarmed_rows(model)) {
        if (is_armed_row(switcher, row)) {
            elements.push_back(render_armed_row(model, row, theme, w));
            continue;
        }
        if (row.kind == SwitcherRowKind::Separator) {
            elements.push_back(ftxui::separator());
            continue;
        }
        Element element = ftxui::text(row.text);
        if (row.kind == SwitcherRowKind::Note || row.kind == SwitcherRowKind::Footer) {
            element = element | ftxui::dim;
        } else {
            if (row.cursor) {
                if (row.session.has_value()) {
                    element = element | ftxui::inverted;
                } else {
                    element = paint(element, ftxui::Color::Cyan, theme) | ftxui::bold;
                }
            }
            if (row.attention) {
                element = paint(element, ftxui::Color::Red, theme);
            }
        }
        elements.push_back(std::move(element));
    }
    Element content = ftxui::vbox(std::move(elements)) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, w);
    return ftxui::window(ftxui::text(std::string(policy.window_title)), std::move(content)) |
           ftxui::clear_under | ftxui::center;
}

Element render_model_picker(const UiModel& model, const Theme& theme) {
    const ModelPickerModel& picker = model.model_picker;
    std::string             current = model.resolved_model;
    const auto              workspace_it = model.workspaces.find(model.activeWorkspaceId);
    if (workspace_it != model.workspaces.end() &&
        !workspace_it->second.activeSessionId().value.empty()) {
        const auto session_it = model.sessions.find(workspace_it->second.activeSessionId());
        if (session_it != model.sessions.end() && !session_it->second.status.model.empty()) {
            current = session_it->second.status.model;
        }
    }
    Elements rows;
    rows.push_back(ftxui::text("model") | ftxui::bold);
    rows.push_back(ftxui::separator());
    if (picker.rows.empty()) {
        rows.push_back(ftxui::text("(no models configured)") | ftxui::dim);
    }
    for (std::size_t index = 0; index < picker.rows.size(); ++index) {
        const ModelPickerRow& row   = picker.rows[index];
        const std::string     label = row.name.empty() ? row.model_id : row.name;
        const bool            is_current = (!row.name.empty() && row.name == current) ||
                                            (!row.model_id.empty() && row.model_id == current);
        std::string line = index == picker.selected ? "> " : "  ";
        line += is_current ? "● " : "  ";
        line += label;
        if (!row.model_id.empty() && row.model_id != label) {
            line += "  " + row.model_id;
        }
        if (!row.endpoint.empty()) {
            line += "  " + row.endpoint;
        }
        Element element = ftxui::text(line);
        if (index == picker.selected) {
            element = paint(element, ftxui::Color::Cyan, theme) | ftxui::bold;
        }
        rows.push_back(element);
    }
    rows.push_back(ftxui::separator());
    rows.push_back(ftxui::text("j/k move · Enter apply · Esc close") | ftxui::dim);
    return ftxui::window(ftxui::text("model"), ftxui::vbox(std::move(rows))) |
           ftxui::clear_under | ftxui::center;
}

// 79-D6 (superseded by 80-D9): the `/rewind` picker, now a full-screen base.
Element render_rewind(const UiModel& model, const Theme& theme, int available_width) {
    (void)available_width;
    const RewindOverlayModel& rewind = model.rewind;
    Elements                  rows;
    rows.push_back(ftxui::text("rewind") | ftxui::bold);
    rows.push_back(ftxui::separator());
    if (rewind.targets.empty()) {
        rows.push_back(ftxui::text("no user turns to rewind") | ftxui::dim);
    } else {
        for (std::size_t index = 0; index < rewind.targets.size(); ++index) {
            std::string line = index == rewind.cursor ? "> " : "  ";
            line += rewind.targets[index].summary;
            if (rewind.targets[index].file_change_count > 0) {
                line += "  (" + std::to_string(rewind.targets[index].file_change_count) +
                        " files)";
            }
            Element element = ftxui::text(line);
            if (index == rewind.cursor) {
                element = paint(element, ftxui::Color::Cyan, theme) | ftxui::bold;
            }
            rows.push_back(element);
        }
    }
    rows.push_back(ftxui::separator());
    rows.push_back(ftxui::text("Up/Down move | Enter select | Esc cancel") | ftxui::dim);
    return ftxui::vbox(std::move(rows)) | ftxui::border;
}

int rewind_action_number(RewindAction action) {
    switch (action) {
        case RewindAction::RestoreCodeAndConversation: return 1;
        case RewindAction::RestoreConversation:        return 2;
        case RewindAction::RestoreCode:                return 3;
        case RewindAction::Cancel:                     return 4;
    }
    return 4;
}

std::string rewind_action_label(RewindAction action) {
    switch (action) {
        case RewindAction::RestoreCodeAndConversation: return "Restore code and conversation";
        case RewindAction::RestoreConversation:        return "Restore conversation";
        case RewindAction::RestoreCode:                return "Restore code";
        case RewindAction::Cancel:                     return "Never mind";
    }
    return "Never mind";
}

// 80-D9: the second-step action menu, a full-screen peer of the picker.
Element render_rewind_action(const UiModel& model, const Theme& theme, int available_width) {
    (void)available_width;
    const RewindActionModel& action = model.rewind_action;
    Elements                 rows;
    rows.push_back(ftxui::text("rewind") | ftxui::bold);
    rows.push_back(ftxui::separator());
    if (action.actions.empty()) {
        rows.push_back(ftxui::text("no actions") | ftxui::dim);
    } else {
        for (std::size_t index = 0; index < action.actions.size(); ++index) {
            std::string line = index == action.cursor ? "> " : "  ";
            line += std::to_string(rewind_action_number(action.actions[index])) + ". " +
                    rewind_action_label(action.actions[index]);
            Element element = ftxui::text(line);
            if (index == action.cursor) {
                element = paint(element, ftxui::Color::Cyan, theme) | ftxui::bold;
            }
            rows.push_back(element);
        }
    }
    rows.push_back(ftxui::separator());
    rows.push_back(ftxui::text("1-4 select | Up/Down move | Enter confirm | Esc cancel") |
                   ftxui::dim);
    return ftxui::vbox(std::move(rows)) | ftxui::border;
}

// 67-D1: UTF-8-safe display-column truncation with a single-glyph ellipsis.
// Returns `text` unchanged when it already fits `max_width` columns (or when the
// budget is empty).
std::string truncate_to_width(std::string_view text, int max_width) {
    if (max_width <= 0) {
        return {};
    }
    if (ftxui::string_width(std::string(text)) <= max_width) {
        return std::string(text);
    }
    if (max_width == 1) {
        return "…";
    }
    const int target = max_width - 1;
    std::string kept;
    int width = 0;
    std::size_t index = 0;
    while (index < text.size()) {
        const std::string_view glyph = glyph_at(text, index);
        if (glyph.empty()) {
            break;
        }
        const int glyph_width = ftxui::string_width(std::string(glyph));
        if (width + glyph_width > target) {
            break;
        }
        kept.append(glyph);
        width += glyph_width;
        index += glyph.size();
    }
    kept += "…";
    return kept;
}

Element render_header(const UiModel& model, const Theme& theme, int width) {
    const auto workspace = model.workspaces.find(model.activeWorkspaceId);
    // 72-D3: the top-left product mark carries the build version.
    std::string title = std::string{"ymh ("} + YMH_VERSION + ")";
    if (workspace != model.workspaces.end() && !workspace->second.cwd.empty()) {
        title += " · " + workspace->second.cwd;
    }
    std::string session_title;
    if (workspace != model.workspaces.end()) {
        const SessionId& active_id = workspace->second.activeSessionId();
        if (!active_id.value.empty()) {
            for (const SessionCell& cell : workspace->second.sessions) {
                if (cell.id == active_id) {
                    // 19 §4.2 (RN6): an unnamed session renders no title at
                    // all; the right-hand slot stays empty.
                    if (!is_display_placeholder_title(cell.title)) {
                        session_title = cell.title;
                    }
                    break;
                }
            }
        }
    }
    // 67-D1: a title up to 120 bytes can exceed a narrow terminal; truncate the
    // right slot to the cells left of the workspace title so the header can
    // never overflow or push the left slot off-screen.
    if (!session_title.empty() && width > 0) {
        const int inner = std::max(1, width - 2);
        const int available = inner - ftxui::string_width(title) - 1;
        session_title = truncate_to_width(session_title, available);
    }
    return ftxui::hbox({paint(ftxui::text(title), ftxui::Color::Cyan, theme) | ftxui::bold,
                        ftxui::filler(), ftxui::text(session_title)});
}

// 58-D3/G1: the breadcrumb row under the header while a child is viewed. The
// root is the active session's display title (never a hardcoded `main`).
Element render_subagent_breadcrumb(const UiModel& model, const Theme& theme) {
    const auto workspace = model.workspaces.find(model.activeWorkspaceId);
    std::string root = "main";
    if (workspace != model.workspaces.end()) {
        const SessionId& active_id = workspace->second.activeSessionId();
        if (!active_id.value.empty()) {
            for (const SessionCell& cell : workspace->second.sessions) {
                if (cell.id == active_id) {
                    if (!is_display_placeholder_title(cell.title)) {
                        root = cell.title;
                    }
                    break;
                }
            }
        }
    }
    std::string text = "↳ " + root;
    for (std::size_t index = 0; index < model.subagent_path.size(); ++index) {
        const SessionId& id = model.subagent_path[index];
        text += " › " + short_id(id);
        const SessionUiState* parent = nullptr;
        if (index == 0) {
            if (workspace != model.workspaces.end()) {
                parent = model.session(workspace->second.activeSessionId());
            }
        } else {
            parent = model.session(model.subagent_path[index - 1]);
        }
        if (parent != nullptr) {
            for (const SubagentView& agent : parent->subagents.agents) {
                if (agent.id == id) {
                    text += std::string(" ") + subagent_status_glyph(agent.status);
                    break;
                }
            }
        }
    }
    if (const SessionUiState* parent = view_parent(model); parent != nullptr) {
        const SessionId& child = model.subagent_path.back();
        for (const SubagentView& agent : parent->subagents.agents) {
            if (agent.id == child && !agent.summary.empty()) {
                text += " · " + agent.summary;
                break;
            }
        }
    }
    return ftxui::hbox({paint(ftxui::text(text), ftxui::Color::Cyan, theme), ftxui::filler(),
                        ftxui::text("Esc return")});
}

// 18 §5: the `/context` overlay. Chrome is exactly 10 rows in every view and
// every size (border 2 + title/status 1 + body 6 + bottom line 1).
constexpr int kContextGridMaxCols = 72;
constexpr int kContextGridMaxRows = 12;
constexpr int kContextGridMinCols = 40;
constexpr int kContextGridMinRows = 10;
constexpr int kContextOverlayChromeRows = 10;
constexpr int kContextOverlayBorderCols = 2;
constexpr int kContextInventoryRows = 6;
constexpr std::string_view kContextFallbackHint =
    "terminal too small for the grid (need >= 40x10)";

constexpr std::array<ContextSegmentKind, 6> kContextSegmentOrder = {
    ContextSegmentKind::SystemPrompt,
    ContextSegmentKind::ToolSchemas,
    ContextSegmentKind::McpToolSchemas,
    ContextSegmentKind::Conversation,
    ContextSegmentKind::CompactionSummary,
    ContextSegmentKind::FreeSpace,
};

ftxui::Color context_segment_color(ContextSegmentKind kind) {
    switch (kind) {
        case ContextSegmentKind::SystemPrompt:
            return ftxui::Color::Blue;
        case ContextSegmentKind::ToolSchemas:
            return ftxui::Color::Green;
        case ContextSegmentKind::McpToolSchemas:
            return ftxui::Color::Magenta;
        case ContextSegmentKind::Conversation:
            return ftxui::Color::Default;
        case ContextSegmentKind::CompactionSummary:
            return ftxui::Color::Cyan;
        case ContextSegmentKind::FreeSpace:
            return ftxui::Color::GrayDark;
    }
    return ftxui::Color::Default;
}

char context_segment_glyph(ContextSegmentKind kind) {
    switch (kind) {
        case ContextSegmentKind::SystemPrompt:
            return 'S';
        case ContextSegmentKind::ToolSchemas:
            return 'T';
        case ContextSegmentKind::McpToolSchemas:
            return 'M';
        case ContextSegmentKind::Conversation:
            return 'C';
        case ContextSegmentKind::CompactionSummary:
            return '~';
        case ContextSegmentKind::FreeSpace:
            return '.';
    }
    return '?';
}

std::string_view context_segment_label(ContextSegmentKind kind) {
    switch (kind) {
        case ContextSegmentKind::SystemPrompt:
            return "system prompt";
        case ContextSegmentKind::ToolSchemas:
            return "tool schemas";
        case ContextSegmentKind::McpToolSchemas:
            return "mcp tool schemas";
        case ContextSegmentKind::Conversation:
            return "conversation";
        case ContextSegmentKind::CompactionSummary:
            return "compaction summary";
        case ContextSegmentKind::FreeSpace:
            return "free";
    }
    return "";
}

std::string format_thousands(std::uint64_t value) {
    const std::string digits = std::to_string(value);
    std::string       out;
    out.reserve(digits.size() + digits.size() / 3);
    for (std::size_t index = 0; index < digits.size(); ++index) {
        if (index > 0 && (digits.size() - index) % 3 == 0) {
            out.push_back(',');
        }
        out.push_back(digits[index]);
    }
    return out;
}

std::string pad_left(const std::string& text, std::size_t width) {
    if (text.size() >= width) {
        return text;
    }
    return std::string(width - text.size(), ' ') + text;
}

std::string pad_right(const std::string& text, std::size_t width) {
    if (text.size() >= width) {
        return text;
    }
    return text + std::string(width - text.size(), ' ');
}

// `tokens * 100 / window`, truncated (floor) to one decimal (18 §5.3 C5).
std::string format_percent(std::uint64_t tokens, std::uint64_t window) {
    if (window == 0) {
        return "—";
    }
    const std::uint64_t tenths = tokens * 1000 / window;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "%";
}

std::string context_title(const ContextSnapshot& snapshot) {
    std::string title;
    if (snapshot.budget.window_tokens > 0) {
        title = "used " + format_thousands(snapshot.used_tokens) + " / window " +
                format_thousands(snapshot.budget.window_tokens) + " (" +
                format_percent(snapshot.used_tokens, snapshot.budget.window_tokens) + ")";
    } else {
        title = "used tokens (budget unknown)";
    }
    title += "  @" + std::to_string(snapshot.captured_sequence);
    return title;
}

std::string context_totals(const ContextSnapshot& snapshot) {
    if (snapshot.budget.window_tokens == 0) {
        return "used " + format_thousands(snapshot.used_tokens) +
               " tokens (budget unknown)  threshold —  reserve —";
    }
    return "used " + format_thousands(snapshot.used_tokens) + " / " +
           format_thousands(snapshot.budget.window_tokens) + " (" +
           format_percent(snapshot.used_tokens, snapshot.budget.window_tokens) +
           ")  threshold " + format_thousands(snapshot.budget.effective_threshold_tokens) +
           "  reserve " + format_thousands(snapshot.budget.reserve_output_tokens);
}

Element render_context_grid(const ContextSnapshot& snapshot, int cols, int rows,
                            const Theme& theme) {
    const int cells_total = cols * rows;
    Elements  lines;
    lines.reserve(static_cast<std::size_t>(rows));
    for (int row = 0; row < rows; ++row) {
        Elements cells;
        cells.reserve(static_cast<std::size_t>(cols));
        for (int col = 0; col < cols; ++col) {
            const ContextSegmentKind kind =
                context_cell_kind(snapshot, cells_total, row * cols + col);
            cells.push_back(paint(ftxui::text(std::string(1, context_segment_glyph(kind))),
                                  context_segment_color(kind), theme));
        }
        lines.push_back(ftxui::hbox(std::move(cells)));
    }
    return ftxui::vbox(std::move(lines));
}

Element render_context_legend(const ContextSnapshot& snapshot, const Theme& theme) {
    const std::uint64_t window = snapshot.budget.window_tokens;
    Elements            rows;
    rows.reserve(kContextSegmentOrder.size());
    for (const ContextSegmentKind kind : kContextSegmentOrder) {
        const ContextSegment* segment = nullptr;
        for (const ContextSegment& candidate : snapshot.segments) {
            if (candidate.kind == kind) {
                segment = &candidate;
                break;
            }
        }
        const std::uint64_t tokens = segment != nullptr ? segment->tokens : 0;
        const std::string   token_text = kind == ContextSegmentKind::FreeSpace && window == 0
                                             ? "—"
                                             : format_thousands(tokens);
        const std::string   pct = window == 0 ? "—" : format_percent(tokens, window);
        const std::string   rest = "  " + pad_right(std::string(context_segment_label(kind)), 20) +
                                   pad_left(token_text, 7) + " tok " + pad_left(pct, 6);
        rows.push_back(ftxui::hbox(
            {paint(ftxui::text(std::string(1, context_segment_glyph(kind))),
                   context_segment_color(kind), theme),
             ftxui::text(rest)}));
    }
    return ftxui::vbox(std::move(rows));
}

Element render_context_inventory(const ContextSnapshot& snapshot, int scroll,
                                 const Theme& theme) {
    (void)theme;
    std::vector<std::string> lines;
    lines.push_back("servers");
    for (const ContextServerEntry& server : snapshot.mcp_servers) {
        std::string line = server.id + "  " + server.state + "  tools=" +
                           std::to_string(server.tool_count);
        if (server.skipped > 0) {
            line += "  skipped=" + std::to_string(server.skipped);
        }
        if (server.has_error) {
            line += "  !";
        }
        lines.push_back(std::move(line));
    }
    lines.push_back("tools");
    for (const ContextToolEntry& tool : snapshot.tools) {
        lines.push_back(tool.name + "  " + tool.provenance + "  ~" +
                        std::to_string(tool.schema_tokens) + " tok");
    }

    const int max_scroll =
        std::max<int>(0, static_cast<int>(lines.size()) - kContextInventoryRows);
    const int first = std::clamp(scroll, 0, max_scroll);
    Elements  rows;
    rows.reserve(kContextInventoryRows);
    for (int index = 0; index < kContextInventoryRows; ++index) {
        const int line_index = first + index;
        if (line_index >= 0 && line_index < static_cast<int>(lines.size())) {
            rows.push_back(ftxui::text(lines[static_cast<std::size_t>(line_index)]));
        } else {
            rows.push_back(ftxui::text(" "));
        }
    }
    return ftxui::vbox(std::move(rows));
}

Element render_context_overlay(const UiModel& model, TerminalSize size, const Theme& theme) {
    const ContextOverlayModel& overlay = model.context;
    const ContextSnapshot&     snapshot = overlay.snapshot;
    const ContextGridGeometry  geometry = context_grid_geometry(size.width, size.height);
    const std::uint64_t        grid_total = snapshot.budget.window_tokens > 0
                                                ? snapshot.budget.window_tokens
                                                : snapshot.used_tokens;
    const bool grid_ok = geometry.cols >= kContextGridMinCols &&
                         geometry.rows >= kContextGridMinRows && geometry.cols > 0 &&
                         geometry.rows > 0 && grid_total > 0;

    Elements content;
    content.push_back(ftxui::text(context_title(snapshot)));
    if (grid_ok) {
        content.push_back(render_context_grid(snapshot, geometry.cols, geometry.rows, theme));
    }
    if (overlay.view == 1) {
        content.push_back(render_context_inventory(snapshot, overlay.scroll, theme));
    } else {
        content.push_back(render_context_legend(snapshot, theme));
    }
    if (!overlay.note.empty()) {
        content.push_back(ftxui::text(overlay.note));
    } else if (grid_ok) {
        content.push_back(ftxui::text(context_totals(snapshot)));
    } else {
        content.push_back(ftxui::text(std::string(kContextFallbackHint)));
    }
    return ftxui::window(ftxui::text(""), ftxui::vbox(std::move(content))) |
           ftxui::clear_under;
}

// 81-D9/81-I10: below this width the dashboard drops the workspace and age
// columns and shortens its footer.
constexpr int kDashboardNarrowWidth = 60;

std::string dashboard_group_name(DashboardGroup group) {
    switch (group) {
        case DashboardGroup::NeedsInput:
            return "Needs input";
        case DashboardGroup::Working:
            return "Working";
        case DashboardGroup::Completed:
            return "Completed";
    }
    return "Completed";
}

std::string dashboard_summary(const DashboardCounts& counts, bool narrow) {
    const std::size_t completed_bucket = counts.completed;
    if (!narrow) {
        return std::to_string(counts.needs_input) + " awaiting input - " +
               std::to_string(counts.working) + " working - " +
               std::to_string(completed_bucket) + " completed";
    }
    std::vector<std::string> parts;
    if (counts.needs_input > 0) {
        parts.push_back(std::to_string(counts.needs_input) + " awaiting input");
    }
    if (counts.working > 0) {
        parts.push_back(std::to_string(counts.working) + " working");
    }
    if (completed_bucket > 0 && parts.size() < 2) {
        parts.push_back(std::to_string(completed_bucket) + " completed");
    }
    std::string joined;
    for (std::size_t index = 0; index < parts.size(); ++index) {
        if (index != 0) {
            joined += " - ";
        }
        joined += parts[index];
    }
    return joined;
}

std::string dashboard_row_text(const UiModel& model, const DashboardRow& row, bool narrow) {
    std::string text = dashboard_status_glyph(row.status);
    text += " ";
    text += dashboard_status_label(row.status);
    text += "  ";
    text += session_row_title(row.title, row.session);
    if (narrow) {
        return text;
    }
    text += "  ";
    text += row.workspace_title;
    if (row.workspace_stopping) {
        text += " [stopping]";
    }
    text += "  ";
    if (row.updatedAt.has_value() && model.catalog.nowMs > 0) {
        text += relative_age_label(model.catalog.nowMs - *row.updatedAt);
    } else {
        text += "-";
    }
    return text;
}

struct DashboardLine {
    std::string    text;
    DashboardGroup group = DashboardGroup::Completed;
    bool           header = false;
    bool           cursor = false;
    bool           armed = false;
};

Element render_dashboard(const UiModel& model, TerminalSize size, const Theme& theme) {
    const SwitcherSourcePolicy& policy = switcher_policy(SwitcherSource::Live);
    const DashboardModel&       dashboard = model.dashboard;
    const DashboardCounts       counts = dashboard.counts();
    const bool                  narrow = size.width < kDashboardNarrowWidth;

    Elements root;
    root.push_back(ftxui::text(std::string(policy.heading)) | ftxui::bold);
    root.push_back(ftxui::text(dashboard_summary(counts, narrow)) | ftxui::dim);
    if (model.switcher.filter.has_value()) {
        root.push_back(ftxui::text("search: " + *model.switcher.filter +
                                   (model.switcher.filter->empty() ? std::string{"_"}
                                                                   : std::string{})) |
                       ftxui::dim);
    }

    if (dashboard.rows.empty()) {
        root.push_back(ftxui::text(model.switcher.filter.has_value()
                                       ? std::string{"No matching sessions."}
                                       : std::string(policy.empty_state)) |
                       ftxui::dim);
        root.push_back(ftxui::text(narrow ? "Enter attach | Esc close"
                                          : std::string(policy.footer)) |
                       ftxui::dim);
        return ftxui::vbox(std::move(root));
    }

    std::vector<DashboardLine> logical;
    const std::array<DashboardGroup, 3> groups{DashboardGroup::NeedsInput,
                                               DashboardGroup::Working,
                                               DashboardGroup::Completed};
    for (const DashboardGroup group : groups) {
        std::vector<std::size_t> indices;
        for (std::size_t index = 0; index < dashboard.rows.size(); ++index) {
            if (dashboard.rows[index].group == group) {
                indices.push_back(index);
            }
        }
        if (indices.empty()) {
            continue;
        }
        logical.push_back({dashboard_group_name(group) + " (" +
                               std::to_string(indices.size()) + ")",
                           group, true, false});
        if (dashboard.collapsed.count(group) != 0) {
            continue;
        }
        for (const std::size_t index : indices) {
            const DashboardRow& row = dashboard.rows[index];
            const bool armed =
                dashboard.stop_arm == EscArm::Armed &&
                dashboard.stop_target.has_value() &&
                dashboard.stop_target->session.has_value() &&
                dashboard.stop_target->workspace == row.workspace &&
                *dashboard.stop_target->session == row.session;
            logical.push_back({dashboard_row_text(model, row, narrow), group, false,
                               index == dashboard.cursor, armed});
        }
    }

    const DashboardGroup cursor_group = dashboard.rows[dashboard.cursor].group;
    std::size_t cursor_line = 0;
    bool        cursor_found = false;
    for (std::size_t index = 0; index < logical.size(); ++index) {
        if (logical[index].cursor) {
            cursor_line = index;
            cursor_found = true;
            break;
        }
    }
    if (!cursor_found) {
        for (std::size_t index = 0; index < logical.size(); ++index) {
            if (logical[index].group == cursor_group) {
                cursor_line = index;
                break;
            }
        }
    }

    int list_space = size.height - 3 - (model.switcher.filter.has_value() ? 1 : 0);
    if (list_space < 1) {
        list_space = 1;
    }
    std::size_t       space = static_cast<std::size_t>(list_space);
    bool              clipped = logical.size() > space;
    const std::size_t content_space = clipped && space > 1 ? space - 1 : space;
    std::size_t       start = 0;
    if (cursor_line >= content_space) {
        start = cursor_line - content_space + 1;
    }
    std::size_t end = std::min(logical.size(), start + content_space);
    clipped = end < logical.size();

    Elements list;
    for (std::size_t index = start; index < end; ++index) {
        Element line = ftxui::text(logical[index].text);
        if (logical[index].header) {
            line = std::move(line) | ftxui::bold;
        }
        if (logical[index].cursor) {
            line = std::move(line) | ftxui::inverted;
        }
        if (logical[index].armed) {
            Elements cells;
            cells.push_back(std::move(line));
            cells.push_back(ftxui::text(" "));
            cells.push_back(stop_daemon_confirm_badge(theme));
            line = ftxui::hbox(std::move(cells));
        }
        list.push_back(std::move(line));
    }
    if (clipped) {
        list.push_back(ftxui::text("... " + std::to_string(logical.size() - end) + " more") |
                       ftxui::dim);
    }
    root.push_back(ftxui::vbox(std::move(list)) | ftxui::flex);

    std::string footer = narrow ? "Enter attach | Esc close" : std::string(policy.footer);
    if (dashboard.exit_arm == EscArm::Armed) {
        footer = "press Ctrl+C again to quit";
    }
    root.push_back(ftxui::text(footer) | ftxui::dim);
    (void)theme;
    return ftxui::vbox(std::move(root));
}

} // namespace

bool composer_move_cursor_vertical(std::string_view draft, std::size_t& cursor,
                                   int direction, int text_width,
                                   std::span<const ChipSpan> chip_spans) {
    if (direction == 0) {
        return false;
    }
    const int         width   = std::max(1, text_width);
    const std::size_t aligned = glyph_floor(draft, cursor);

    std::vector<std::size_t> starts;
    std::vector<int>         widths;
    for (std::size_t index = 0; index < draft.size();) {
        const std::size_t length = glyph_len(draft, index);
        starts.push_back(index);
        widths.push_back(ftxui::string_width(std::string(draft.substr(index, length))));
        index += length;
    }
    const GlyphWrap   wrap        = wrap_glyphs(widths, width);
    const std::size_t glyph_count = starts.size();

    std::size_t caret = 0;
    while (caret < glyph_count && starts[caret] < aligned) {
        ++caret;
    }

    // Caret boundary positions (59-D7): boundary i < n sits before glyph i;
    // boundary n is the renderer's phantom cell after the last glyph (59-D1),
    // which starts a fresh row when the final row is full.
    std::vector<int> boundary_row(glyph_count + 1, 0);
    std::vector<int> boundary_column(glyph_count + 1, 0);
    for (std::size_t index = 0; index < glyph_count; ++index) {
        boundary_row[index]    = wrap.glyph_row[index];
        boundary_column[index] = wrap.glyph_column[index];
    }
    if (glyph_count > 0) {
        const int last_row   = wrap.glyph_row[glyph_count - 1];
        const int end_column = wrap.glyph_column[glyph_count - 1] + widths[glyph_count - 1];
        if (end_column < width) {
            boundary_row[glyph_count]    = last_row;
            boundary_column[glyph_count] = end_column;
        } else {
            boundary_row[glyph_count]    = last_row + 1;
            boundary_column[glyph_count] = 0;
        }
    }

    const int target_row = boundary_row[caret] + direction;
    if (target_row < 0 || target_row > boundary_row[glyph_count]) {
        return false;
    }

    // Boundaries are ordered by row then column; the last one at or before the
    // current column clamps to the target row's end when that row is shorter.
    std::size_t target = caret;
    bool        found  = false;
    for (std::size_t index = 0; index <= glyph_count; ++index) {
        if (boundary_row[index] == target_row &&
            boundary_column[index] <= boundary_column[caret]) {
            target = index;
            found  = true;
        }
    }
    if (!found) {
        return false;
    }
    cursor = target < glyph_count ? starts[target] : draft.size();
    // 86-A9: never rest the caret strictly inside a chip; snap to the nearest
    // chip edge by byte distance (tie -> the chip's start).
    for (const ChipSpan& span : chip_spans) {
        if (span.first < cursor && cursor < span.second) {
            const std::size_t to_start = cursor - span.first;
            const std::size_t to_end   = span.second - cursor;
            cursor = to_start <= to_end ? span.first : span.second;
            break;
        }
    }
    return true;
}

const char* subagent_status_glyph(SubagentStatus status) {
    switch (status) {
        case SubagentStatus::Running:
            return ">";
        case SubagentStatus::Completed:
            return "✓";
        case SubagentStatus::Failed:
            return "✗";
        case SubagentStatus::Cancelled:
            return "-";
    }
    return "?";
}

ContextGridGeometry context_grid_geometry(int width, int height) noexcept {
    ContextGridGeometry geometry;
    const int           inner_width = std::max(width - kContextOverlayBorderCols, 0);
    geometry.cols = std::clamp(inner_width, 0, kContextGridMaxCols);
    geometry.rows = std::clamp(height - kContextOverlayChromeRows, 0, kContextGridMaxRows);
    return geometry;
}

ContextSegmentKind context_cell_kind(const ContextSnapshot& snapshot, int cells_total,
                                     int cell_index) noexcept {
    if (cells_total <= 0 || cell_index < 0 || cell_index >= cells_total) {
        return ContextSegmentKind::FreeSpace;
    }
    const std::uint64_t grid_total = snapshot.budget.window_tokens > 0
                                         ? snapshot.budget.window_tokens
                                         : snapshot.used_tokens;
    if (grid_total == 0) {
        return ContextSegmentKind::FreeSpace;
    }
    const std::uint64_t lo = static_cast<std::uint64_t>(cell_index) * grid_total /
                             static_cast<std::uint64_t>(cells_total);
    std::uint64_t running = 0;
    for (const ContextSegment& segment : snapshot.segments) {
        if (lo >= running && lo < running + segment.tokens) {
            return segment.kind;
        }
        running += segment.tokens;
    }
    return ContextSegmentKind::FreeSpace;
}

LayoutMode calculate_layout(int width) {
    if (width < 90) {
        return LayoutMode::Narrow;
    }
    if (width <= 130) {
        return LayoutMode::Normal;
    }
    return LayoutMode::Wide;
}

Element build_ui(const UiModel& model, TerminalSize size, const Theme& theme,
                 TranscriptMetrics* out) {
    const SessionUiState* active = nullptr;
    const auto workspace = model.workspaces.find(model.activeWorkspaceId);
    if (workspace != model.workspaces.end()) {
        const auto session = model.sessions.find(workspace->second.activeSessionId());
        if (session != model.sessions.end()) {
            active = &session->second;
        }
    }
    // 49-D1: the zero-workspace empty screen has a composer (draft + hints) but
    // no conversation; `composer` is that state, `pane` is the transcript.
    // 58-E35: the transcript/strip/scroll-hint/composer/status all resolve from
    // `viewedSession()`, falling back to the active session (also for the
    // missing-state case) when it is nullptr.
    const SessionUiState* viewed = model.viewedSession();
    const SessionUiState* pane = viewed != nullptr ? viewed : active;
    const SessionUiState* composer = pane;
    if (composer == nullptr && model.workspaces.empty()) {
        composer = &model.pendingComposer;
    }

    Elements above;
    above.push_back(render_header(model, theme, size.width));
    if (!model.subagent_path.empty()) {
        above.push_back(render_subagent_breadcrumb(model, theme));
    }
    above.push_back(ftxui::separator());
    // 48-D7.3: the conversation pane sits inside the border and carries a
    // vscroll_indicator, so the tool line truncates to the content box, not the
    // terminal width.
    const int content_width = size.width > 3 ? size.width - 3 : 1;
    const RenderContext context{.width = size.width,
                                .content_width = content_width,
                                .theme = theme,
                                .compact = false,
                                .spinner_frame = model.spinner.frame};
    // 49-D2: with zero workspaces the transcript is empty (no `(no active
    // session)` placeholder); the prompt box and status bar remain.
    Element transcript;
    if (model.workspaces.empty()) {
        transcript = ftxui::text("") | ftxui::flex;
    } else if (pane == nullptr && model.stoppedWorkspace.has_value()) {
        transcript =
            (ftxui::vbox({ftxui::text("workspace " + model.stoppedWorkspace->label +
                                      " stopped — press Enter to restart it"),
                          ftxui::text("")}) |
             ftxui::flex);
    } else {
        transcript = render_conversation(pane, context, out) | ftxui::flex;
    }

    Elements below;
    if (pane != nullptr && !pane->scroll.following) {
        below.push_back(render_scroll_hint(pane, theme));
    }
    below.push_back(ftxui::separator());
    if (pane != nullptr && !pane->subagents.agents.empty()) {
        below.push_back(render_subagents(pane, theme));
    }
    if (composer != nullptr && !composer->command_hints.empty()) {
        below.push_back(render_command_hints(composer, theme));
    }
    if (composer != nullptr && !composer->mention_hints.empty() &&
        !composer->mentions_dismissed) {
        below.push_back(render_mention_hints(composer, theme));
    }
    // The vbox below is wrapped in `ftxui::border`, so the row content has
    // `size.width - 2` columns available; the status fit math must use that
    // inner width or the right-aligned aggregate is clipped (25 review H3).
    const int status_width = size.width > 2 ? size.width - 2 : 1;
    Element status = render_status(model, pane, theme, status_width);

    // 62-D1: the composer may use only the height left after the fixed chrome;
    // the transcript is the flex row that collapses to make room, so the
    // composer (and its caret) can never be clipped off the bottom edge.
    const auto min_rows = [](Element& element) {
        element->ComputeRequirement();
        return element->requirement().min_y;
    };
    const int inner_height = size.height > 2 ? size.height - 2 : 1;
    int reserved = 0;
    for (Element& element : above) {
        reserved += min_rows(element);
    }
    for (Element& element : below) {
        reserved += min_rows(element);
    }
    reserved += min_rows(status);
    const int composer_space = std::max(0, inner_height - reserved);
    const bool composer_pad = composer_space >= kComposerPaddingRows + 1;
    const int composer_rows = std::min(
        kComposerMaxRows,
        std::max(1, composer_space - (composer_pad ? kComposerPaddingRows : 0)));

    Elements rows;
    rows.reserve(above.size() + below.size() + 3);
    for (Element& element : above) {
        rows.push_back(std::move(element));
    }
    rows.push_back(std::move(transcript));
    for (Element& element : below) {
        rows.push_back(std::move(element));
    }
    // 62-D2 (Rev 3): scoped to the rendered composer's session (the composer's
    // own turn or streaming reasoning), so a background workspace animating
    // cannot hide the caret here. A recent edit to THAT session forces `Bar` for
    // the grace window, so typing/steering during the focused turn's own spinner
    // keeps a visible caret. Trade-off: a background animation still drives the
    // repaint timer, so a visible caret may briefly traverse the screen; the
    // pre-61 behavior was to hide it always, which made typing impossible to see.
    // This residual is accepted and recorded in 62-F9.
    const bool composer_editing =
        composer != nullptr && composer->composer_input_at.has_value() &&
        std::chrono::steady_clock::now() - *composer->composer_input_at < kComposerCaretGrace;
    const bool focused_animating =
        composer != nullptr &&
        (is_active_state(composer->agent_state) ||
         UiModel::session_has_streaming_reasoning(*composer));
    const bool animating = focused_animating && !composer_editing;
    rows.push_back(
        render_input(model, theme, size.width, composer_rows, animating, composer_pad));
    rows.push_back(std::move(status));

    Element main = ftxui::vbox(std::move(rows)) | ftxui::border;
    // 81-D1/81-I1: the base is selected by `dashboard.open` (not `mode`), so an
    // overlay raised from the dashboard composes over the dashboard, never the
    // conversation.
    Element base =
        model.dashboard.open     ? render_dashboard(model, size, theme)
        : model.rewind_action.open ? render_rewind_action(model, theme, size.width)
        : model.rewind.open        ? render_rewind(model, theme, size.width)
                                   : std::move(main);
    if (model.exitConfirm.open) {
        return ftxui::dbox({base, render_exit_confirm(model, theme)});
    }
    if (model.dialog.open) {
        return ftxui::dbox({base, render_dialog(model, theme)});
    }
    if (model.mode == UiMode::Context && model.context.open) {
        return ftxui::dbox({base, render_context_overlay(model, size, theme)});
    }
    if (model.mode == UiMode::Switcher) {
        return ftxui::dbox({base, render_switcher(model, theme, size.width)});
    }
    if (model.mode == UiMode::ModelPicker && model.model_picker.visible) {
        return ftxui::dbox({base, render_model_picker(model, theme)});
    }
    return base;
}

std::string render_to_ansi(const UiModel& model, TerminalSize size, const Theme& theme) {
    Element element = build_ui(model, size, theme);
    ftxui::Screen screen =
        ftxui::Screen::Create(ftxui::Dimensions{size.width, size.height});
    ftxui::Render(screen, element);
    return screen.ToString();
}

ftxui::Element apply_presentation(ftxui::Element element, Presentation presentation,
                                  const Theme& theme) {
    switch (presentation) {
        case Presentation::UserAuthored:
            if (theme.color) {
                element = element | ftxui::color(theme.user_foreground);
            }
            return element | ftxui::bold;
        case Presentation::Intermediate:
        case Presentation::Chrome:
            return element | ftxui::dim;
        case Presentation::FinalAnswer:
            return element;
    }
    return element;
}

StyledLine truncate_spans(const StyledLine& line, int max_width) {
    int total = 0;
    for (const StyledSpan& span : line) {
        total += ftxui::string_width(span.text);
    }
    if (total <= max_width) {
        return line;
    }
    if (max_width <= 0) {
        StyledSpan ellipsis;
        ellipsis.text  = "…";
        ellipsis.color = ftxui::Color::GrayLight;
        return StyledLine{std::move(ellipsis)};
    }
    const int target = max_width - 1;
    StyledLine kept;
    int        width = 0;
    bool       truncated = false;
    for (const StyledSpan& span : line) {
        StyledSpan current = span;
        current.text.clear();
        std::size_t index = 0;
        while (index < span.text.size()) {
            const std::string_view glyph = glyph_at(span.text, index);
            if (glyph.empty()) {
                break;
            }
            const int glyph_width = ftxui::string_width(std::string(glyph));
            if (width + glyph_width > target) {
                truncated = true;
                break;
            }
            current.text.append(glyph);
            width += glyph_width;
            index += glyph.size();
        }
        if (!current.text.empty()) {
            kept.push_back(std::move(current));
        }
        if (truncated) {
            break;
        }
    }
    if (!kept.empty()) {
        kept.back().text += "…";
    } else {
        StyledSpan ellipsis;
        ellipsis.text  = "…";
        ellipsis.color = ftxui::Color::GrayLight;
        kept.push_back(std::move(ellipsis));
    }
    return kept;
}

std::string summarize_tool_arguments(std::string_view tool_name,
                                     std::string_view arguments_json) {
    const auto collapse_whitespace = [](std::string_view text) {
        std::string collapsed;
        bool        pending_space = false;
        for (const char character : text) {
            if (character == ' ' || character == '\t' || character == '\n' ||
                character == '\r') {
                pending_space = !collapsed.empty();
                continue;
            }
            if (pending_space) {
                collapsed += ' ';
                pending_space = false;
            }
            collapsed += character;
        }
        return collapsed;
    };

    nlohmann::json parsed = nlohmann::json::parse(arguments_json, nullptr, false);
    if (parsed.is_discarded()) {
        return std::string(arguments_json);
    }
    if (!parsed.is_object()) {
        return parsed.dump();
    }
    const bool shell = tool_name == "shell" || tool_name == "bash";
    static constexpr std::array<std::string_view, 6> kPreferredKeys = {
        "command", "path", "pattern", "query", "url", "name"};
    for (const std::string_view key : kPreferredKeys) {
        const auto value = parsed.find(key);
        if (value == parsed.end() || value->is_null()) {
            continue;
        }
        if (value->is_string()) {
            std::string text = value->get<std::string>();
            if (shell) {
                text = collapse_whitespace(text);
            }
            return text;
        }
        return value->dump();
    }
    return parsed.dump();
}

} // namespace ymh::ui
