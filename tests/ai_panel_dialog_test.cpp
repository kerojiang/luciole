#include "core/input/key_modifiers.h"
#include "core/input/keybind_action.h"
#include "core/input/keybind_matcher.h"
#include "i18n/i18n.h"
#include "render/scene/input_dispatcher.h"
#include "test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/glyph.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/select.h"
#include "ui/dialogs/ai_panel_dialog.h"

#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <unistd.h>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
  void testStopSendExclusiveAndSubmitWhileBusy() {
    std::vector<std::string> sent;
    AiPanelDialog dialog(
        [&](const std::string& text, const std::vector<luciole::ai::AiAttachment>&) { sent.push_back(text); }, [] {},
        [] {}, [] {}, [] {}
    );
    dialog.setConfigurationEnabled(true);
    dialog.setBusy(false);
    TEST_CHECK(dialog.sendButton() != nullptr && dialog.stopButton() != nullptr);
    TEST_CHECK(dialog.sendButton()->visible());
    TEST_CHECK(!dialog.stopButton()->visible());
    TEST_CHECK(!dialog.sendButton()->enabled());

    dialog.setInstruction("hello", false);
    TEST_CHECK(dialog.sendButton()->enabled());
    TEST_CHECK(!dialog.stopButton()->visible());

    dialog.setBusy(true, "thinking");
    TEST_CHECK(dialog.sendButton()->visible());
    TEST_CHECK(dialog.sendButton()->enabled());
    TEST_CHECK(dialog.stopButton()->visible());
    TEST_CHECK(dialog.stopButton()->enabled());
    TEST_CHECK(dialog.instructionInput()->enabled());

    // Enter while busy submits the new message; the controller queues it without interrupting the active turn.
    dialog.setInstruction("send another question", false);
    dialog.submitInput();
    TEST_CHECK(sent.size() == 1);
    TEST_CHECK(sent.front() == "send another question");
    TEST_CHECK(dialog.instructionInput()->value().empty());
    // With no text and while busy, the send button stays hidden.
    TEST_CHECK(!dialog.sendButton()->visible());

    dialog.setBusy(false);
    TEST_CHECK(dialog.sendButton()->visible());
    TEST_CHECK(!dialog.stopButton()->visible());
    TEST_CHECK(!dialog.sendButton()->enabled());
  }

  void testHeaderProfileSelectAndIconButtons() {
    std::vector<luciole::ai::AiProfile> profiles{
        {.name = "local",
         .provider = "openai-compatible",
         .baseUrl = "http://127.0.0.1:11434/v1",
         .apiKey = {},
         .model = "qwen2.5"},
        {.name = "remote",
         .provider = "openai-compatible",
         .baseUrl = "https://example.com/v1",
         .apiKey = {},
         .model = "gpt-4o-mini"},
    };
    std::string chosen;
    AiPanelDialog dialog(
        [](const std::string&, const std::vector<luciole::ai::AiAttachment>&) {}, [] {}, [] {}, [] {}, [] {},
        [&chosen](const std::string& name) { chosen = name; }
    );
    dialog.setProfiles(profiles, "remote");
    TEST_CHECK(dialog.profileSelect() != nullptr);
    TEST_CHECK(dialog.profileSelect()->selectedIndex() == 1);
    const std::string selected = std::string(dialog.profileSelect()->selectedText());
    TEST_CHECK(selected.contains("gpt-4o-mini"));
    TEST_CHECK(selected.contains("OpenAI"));

    // Choosing another entry reports its profile name.
    dialog.profileSelect()->setSelectedIndex(0);
    TEST_CHECK(chosen == "local");

    // Send and stop are icon-only buttons (no visible text label, a glyph instead).
    TEST_CHECK(dialog.sendButton()->label() == nullptr || dialog.sendButton()->label()->text().empty());
    TEST_CHECK(dialog.sendButton()->glyph() != nullptr);
    TEST_CHECK(dialog.stopButton()->label() == nullptr || dialog.stopButton()->label()->text().empty());
    TEST_CHECK(dialog.stopButton()->glyph() != nullptr);

    TEST_CHECK(!dialog.copyNoticeVisible());
  }

  void testPendingAttachmentsAndPaste() {
    std::vector<std::string> sentTexts;
    std::vector<std::vector<luciole::ai::AiAttachment>> sentAttachments;
    int pasteRequests = 0;
    bool interceptPaste = true;
    std::string addedPath;
    AiPanelDialog dialog(
        [&](const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments) {
          sentTexts.push_back(text);
          sentAttachments.push_back(attachments);
        },
        [] {}, [] {}, [] {}, [] {}, [](const std::string&) {},
        [&] {
          ++pasteRequests;
          return interceptPaste;
        },
        [&](const std::string& path) { addedPath = path; }
    );
    dialog.setConfigurationEnabled(true);
    dialog.setBusy(false);
    TEST_CHECK(dialog.attachButton() != nullptr && dialog.attachButton()->enabled());
    TEST_CHECK(dialog.fileInput() != nullptr);
    TEST_CHECK(!dialog.attachInputVisible());

    // Ctrl+V is only intercepted when the controller claims the clipboard content.
    TEST_CHECK(dialog.pasteFromClipboard());
    TEST_CHECK(pasteRequests == 1);
    interceptPaste = false;
    TEST_CHECK(!dialog.pasteFromClipboard());
    TEST_CHECK(pasteRequests == 2);

    const luciole::ai::AiAttachment image{
        .kind = luciole::ai::AiAttachmentKind::Image,
        .name = "clipboard.png",
        .mimeType = "image/png",
        .data = "iVBORw0KGgo=",
    };
    // An attachment alone enables sending and reaches the controller on submit.
    TEST_CHECK(dialog.addPendingAttachment(image));
    TEST_CHECK(dialog.pendingAttachments().size() == 1);
    TEST_CHECK(dialog.sendButton()->enabled());
    dialog.submitInput();
    TEST_CHECK(sentTexts.size() == 1);
    TEST_CHECK(sentTexts.front().empty());
    TEST_CHECK(sentAttachments.size() == 1 && sentAttachments.front().size() == 1);
    TEST_CHECK(sentAttachments.front().front() == image);
    TEST_CHECK(dialog.pendingAttachments().empty());
    TEST_CHECK(!dialog.sendButton()->enabled());

    // Removing attachments refreshes the pending list and the send button.
    const luciole::ai::AiAttachment textFile{
        .kind = luciole::ai::AiAttachmentKind::Text,
        .name = "notes.txt",
        .mimeType = "text/plain",
        .data = "hello",
    };
    TEST_CHECK(dialog.addPendingAttachment(textFile));
    TEST_CHECK(dialog.addPendingAttachment(image));
    dialog.removePendingAttachment(0);
    TEST_CHECK(dialog.pendingAttachments().size() == 1);
    TEST_CHECK(dialog.pendingAttachments().front() == image);

    // The pending list rejects attachments past the limit.
    while (dialog.pendingAttachments().size() < luciole::ai::kMaxPendingAttachments) {
      TEST_CHECK(dialog.addPendingAttachment(textFile));
    }
    TEST_CHECK(!dialog.addPendingAttachment(textFile));
    dialog.clearPendingAttachments();
    TEST_CHECK(dialog.pendingAttachments().empty());

    // The paperclip row commits typed paths to the controller.
    dialog.setAttachInputVisible(true);
    TEST_CHECK(dialog.attachInputVisible());
    dialog.fileInput()->setValue("./notes.txt");
    dialog.submitFilePath();
    TEST_CHECK(addedPath == "./notes.txt");
    TEST_CHECK(!dialog.attachInputVisible());

    // Attachment controls follow the configuration-enabled state.
    dialog.setConfigurationEnabled(false);
    TEST_CHECK(!dialog.attachButton()->enabled());
    TEST_CHECK(!dialog.pasteFromClipboard());
    TEST_CHECK(pasteRequests == 2);
  }

  void testInputAndProfileEdges() {
    std::vector<std::string> sent;
    std::string selectedProfile;
    AiPanelDialog dialog(
        [&](const std::string& text, const std::vector<luciole::ai::AiAttachment>&) { sent.push_back(text); }, [] {},
        [] {}, [] {}, [] {}, [&](const std::string& name) { selectedProfile = name; }
    );
    TEST_CHECK(!dialog.pasteFromClipboard());
    TEST_CHECK(selectedProfile.empty());

    // An empty profile list clears the selection; a later list with an unknown active name falls back to the first.
    dialog.setProfiles({}, "missing");
    TEST_CHECK(dialog.profileSelect()->selectedIndex() != 0);
    TEST_CHECK(dialog.profileSelect()->selectedText().empty());
    dialog.setProfiles(
        {{.name = "first",
          .provider = "openai-compatible",
          .baseUrl = "http://localhost/v1",
          .apiKey = {},
          .model = "m1"},
         {.name = "second",
          .provider = "openai-compatible",
          .baseUrl = "http://localhost/v1",
          .apiKey = {},
          .model = "m2"}},
        "unknown"
    );
    TEST_CHECK(dialog.profileSelect()->selectedIndex() == 0);
    const std::string firstText(dialog.profileSelect()->selectedText());
    TEST_CHECK(firstText.contains("first"));
    TEST_CHECK(firstText.contains("m1"));
    // Selecting programmatically must not report a change until the user picks another entry.
    TEST_CHECK(selectedProfile.empty());

    // Disabled configuration blocks submitting even with prefilled text and disables profile selection.
    dialog.setConfigurationEnabled(false);
    dialog.setInstruction("  should not send  ", false);
    TEST_CHECK(!dialog.sendButton()->enabled());
    TEST_CHECK(!dialog.profileSelect()->enabled());
    dialog.submitInput();
    TEST_CHECK(sent.empty());
    TEST_CHECK(dialog.instructionInput()->value() == "  should not send  ");

    // Whitespace-only input is not submittable and stays untouched when submitted.
    dialog.setConfigurationEnabled(true);
    TEST_CHECK(dialog.profileSelect()->enabled());
    dialog.setInstruction("  \n\t ", false);
    TEST_CHECK(!dialog.sendButton()->enabled());
    dialog.submitInput();
    TEST_CHECK(sent.empty());
    TEST_CHECK(dialog.instructionInput()->value() == "  \n\t ");

    // Surrounding whitespace is trimmed before sending.
    dialog.setInstruction("  hello  ", false);
    TEST_CHECK(dialog.sendButton()->enabled());
    dialog.submitInput();
    TEST_CHECK(sent.size() == 1 && sent.front() == "hello");
    TEST_CHECK(dialog.instructionInput()->value().empty());
    TEST_CHECK(!dialog.sendButton()->enabled());

    // Attachments allow submitting text that is only whitespace.
    const luciole::ai::AiAttachment file{
        .kind = luciole::ai::AiAttachmentKind::Text, .name = "a.txt", .mimeType = "text/plain", .data = "body"
    };
    TEST_CHECK(dialog.addPendingAttachment(file));
    dialog.setInstruction("   ", false);
    TEST_CHECK(dialog.sendButton()->enabled());
    dialog.submitInput();
    TEST_CHECK(sent.size() == 2 && sent.back().empty());
    TEST_CHECK(dialog.pendingAttachments().empty());

    dialog.setAttachInputVisible(true);
    dialog.fileInput()->setValue("   ");
    dialog.submitFilePath();
    TEST_CHECK(dialog.attachInputVisible());
    TEST_CHECK(dialog.fileInput()->value() == "   ");
    dialog.setAttachInputVisible(false);
    TEST_CHECK(!dialog.attachInputVisible());
    TEST_CHECK(dialog.fileInput()->value().empty());

    // Out-of-range removals and empty clears are safe no-ops.
    dialog.removePendingAttachment(99);
    dialog.clearPendingAttachments();
    dialog.clearPendingAttachments();
    TEST_CHECK(dialog.pendingAttachments().empty());
    TEST_CHECK(dialog.addPendingAttachment(file));
    dialog.removePendingAttachment(0);
    TEST_CHECK(dialog.pendingAttachments().empty());
  }

  std::size_t countGlyphs(Node& node) {
    std::size_t count = dynamic_cast<Glyph*>(&node) != nullptr ? 1 : 0;
    for (const auto& child : node.children()) {
      count += countGlyphs(*child);
    }
    return count;
  }

  Button* findButtonByText(Node& node, std::string_view text) {
    if (auto* button = dynamic_cast<Button*>(&node);
        button != nullptr && button->label() != nullptr && button->label()->text() == text) {
      return button;
    }
    for (const auto& child : node.children()) {
      if (auto* found = findButtonByText(*child, text)) {
        return found;
      }
    }
    return nullptr;
  }

  bool hasLabelText(Node& node, std::string_view text) {
    if (const auto* label = dynamic_cast<Label*>(&node); label != nullptr && label->text() == text) {
      return true;
    }
    for (const auto& child : node.children()) {
      if (hasLabelText(*child, text)) {
        return true;
      }
    }
    return false;
  }

  void testSessionAndTranslateButtons() {
    int newCount = 0;
    int exportCount = 0;
    int retryCount = 0;
    int translateCount = 0;
    int deleteCount = 0;
    AiPanelDialog dialog(
        [](const std::string&, const std::vector<luciole::ai::AiAttachment>&) {}, [] {}, [] {}, [] {}, [] {},
        [](const std::string&) {}, [] { return false; }, [](const std::string&) {}, [](const std::string&) {},
        [&] { ++newCount; }, [&] { ++exportCount; }, [&] { ++retryCount; }, [&] { ++translateCount; },
        [&] { ++deleteCount; }
    );
    TEST_CHECK(dialog.translateButton() != nullptr);
    TEST_CHECK(dialog.translateButton()->enabled());
    dialog.setConfigurationEnabled(false);
    TEST_CHECK(!dialog.translateButton()->enabled());
    dialog.setConfigurationEnabled(true);
    TEST_CHECK(dialog.translateButton()->enabled());

    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);
    const auto press = [&](Button* button) {
      TEST_CHECK(button != nullptr);
      TEST_CHECK(button->inputArea() != nullptr);
      TEST_CHECK(button->enabled());
      dispatcher.setFocus(button->inputArea());
      dispatcher.keyEvent(XKB_KEY_space, ' ', 0, true, false);
    };
    press(dialog.translateButton());
    TEST_CHECK(translateCount == 1);
    press(findButtonByText(dialog, i18n::tr("ai.session.new")));
    TEST_CHECK(newCount == 1);
    press(findButtonByText(dialog, i18n::tr("ai.session.export")));
    TEST_CHECK(exportCount == 1);
    press(findButtonByText(dialog, i18n::tr("ai.session.delete")));
    TEST_CHECK(deleteCount == 1);
    press(findButtonByText(dialog, i18n::tr("ai.chat.retry")));
    TEST_CHECK(retryCount == 1);

    // clearMessages removes every bubble, including the welcome/tool rows.
    const std::size_t baseline = countGlyphs(dialog);
    dialog.addUserMessage("hello", {});
    TEST_CHECK(countGlyphs(dialog) == baseline + 1);
    dialog.addToolMessage("tool output");
    TEST_CHECK(countGlyphs(dialog) == baseline + 1);
    dialog.clearMessages();
    TEST_CHECK(countGlyphs(dialog) == baseline);

    // Submitting the attach-path row with an empty path reports it instead of doing nothing.
    dialog.setAttachInputVisible(true);
    TEST_CHECK(dialog.attachInputVisible());
    TEST_CHECK(!hasLabelText(dialog, i18n::tr("ai.chat.file-path-empty")));
    dialog.submitFilePath();
    TEST_CHECK(hasLabelText(dialog, i18n::tr("ai.chat.file-path-empty")));
    TEST_CHECK(dialog.attachInputVisible());
  }

  void testHistoryNavigation() {
    std::vector<std::string> sent;
    AiPanelDialog dialog(
        [&](const std::string& text, const std::vector<luciole::ai::AiAttachment>&) { sent.push_back(text); }, [] {},
        [] {}, [] {}, [] {}
    );
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);
    dispatcher.setFocus(dialog.instructionInput()->inputArea());
    const auto pressKey = [&](std::uint32_t sym, std::uint32_t modifiers = 0) {
      dispatcher.keyEvent(sym, 0, modifiers, true, false);
    };
    const auto value = [&] { return dialog.instructionInput()->value(); };

    // No message sent yet: Up/Down do not fill anything.
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value().empty());
    pressKey(XKB_KEY_Down);
    TEST_CHECK(value().empty());

    dialog.setInstruction("first", false);
    dialog.submitInput();
    dialog.setInstruction("second", false);
    dialog.submitInput();
    TEST_CHECK(sent.size() == 2);
    TEST_CHECK(value().empty());

    // Up walks back through sent messages and stops at the oldest one.
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "second");
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "first");
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "first");

    // Down walks forward and restores the draft that was present before navigating.
    dialog.setInstruction("draft", false);
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "second");
    pressKey(XKB_KEY_Down);
    TEST_CHECK(value() == "draft");
    pressKey(XKB_KEY_Down);
    TEST_CHECK(value() == "draft");

    // Plain Down from the newest entry restores the saved draft.
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "second");
    pressKey(XKB_KEY_Down);
    TEST_CHECK(value() == "draft");

    // Editing a recalled entry ends history browsing; Down no longer replaces the edit.
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "second");
    dispatcher.keyEvent(XKB_KEY_x, 'x', 0, true, false);
    TEST_CHECK(value() == "secondx");
    pressKey(XKB_KEY_Down);
    TEST_CHECK(value() == "secondx");

    // Modifier chords (for example Shift+Up for selection) are not treated as history navigation.
    dialog.setInstruction("current", false);
    pressKey(XKB_KEY_Up, KeyMod::Shift);
    TEST_CHECK(value() == "current");

    // Attachment-only sends and whitespace-only input do not add empty history entries.
    const luciole::ai::AiAttachment file{
        .kind = luciole::ai::AiAttachmentKind::Text, .name = "a.txt", .mimeType = "text/plain", .data = "body"
    };
    TEST_CHECK(dialog.addPendingAttachment(file));
    dialog.setInstruction("   ", false);
    dialog.submitInput();
    dialog.setInstruction("  spaced  ", false);
    dialog.submitInput();
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "spaced");
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "second");
    pressKey(XKB_KEY_Up);
    TEST_CHECK(value() == "first");
  }

  void testMessageAvatars() {
    AiPanelDialog dialog(
        [](const std::string&, const std::vector<luciole::ai::AiAttachment>&) {}, [] {}, [] {}, [] {}, [] {}
    );
    const std::size_t initialGlyphs = countGlyphs(dialog);
    dialog.addUserMessage("hello", {});
    TEST_CHECK(countGlyphs(dialog) == initialGlyphs + 1);
    dialog.addAssistantMessage("reply");
    TEST_CHECK(countGlyphs(dialog) == initialGlyphs + 2);

    // User messages with only attachments still carry an avatar.
    const luciole::ai::AiAttachment file{
        .kind = luciole::ai::AiAttachmentKind::Text, .name = "a.txt", .mimeType = "text/plain", .data = "body"
    };
    dialog.addUserMessage("", {file});
    TEST_CHECK(countGlyphs(dialog) == initialGlyphs + 3);

    // Centered tool/status lines stay avatar-free.
    dialog.addToolMessage("tool output");
    TEST_CHECK(countGlyphs(dialog) == initialGlyphs + 3);

    // A batch plan bubble is centered and avatar-free as well.
    dialog.addPlanMessage({"Read a.txt", "Write b.txt"});
    TEST_CHECK(countGlyphs(dialog) == initialGlyphs + 3);
    dialog.addPlanMessage({});
    TEST_CHECK(countGlyphs(dialog) == initialGlyphs + 3);
  }
  void testInlineFilePicker() {
    const auto dir = std::filesystem::temp_directory_path() / ("luciole-ai-picker-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    {
      std::ofstream out((dir / "sample.txt").string(), std::ios::binary);
    }

    std::string picked;
    AiPanelDialog dialog(
        [](const std::string&, const std::vector<luciole::ai::AiAttachment>&) {}, [] {}, [] {}, [] {}, [] {}, {}, {},
        [&picked](const std::string& path) { picked = path; }
    );
    dialog.setContext(dir.string(), {});
    dialog.toggleFilePicker();
    TEST_CHECK(dialog.filePickerVisible());
    TEST_CHECK(dialog.attachInputVisible());
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);
    Button* sample = findButtonByText(dialog, "sample.txt");
    TEST_CHECK(sample != nullptr);
    if (sample != nullptr) {
      dispatcher.setFocus(sample->inputArea());
      dispatcher.keyEvent(XKB_KEY_space, ' ', 0, true, false);
    }
    TEST_CHECK(picked == (dir / "sample.txt").string());
    TEST_CHECK(!dialog.filePickerVisible());
    std::filesystem::remove_all(dir);
  }
  void testTurnActionsAndPlanCollapse() {
    int continued = 0;
    int regenerated = 0;
    int edited = 0;
    AiPanelDialog dialog(
        [](const std::string&, const std::vector<luciole::ai::AiAttachment>&) {}, [] {}, [] {}, [] {}, [] {}
    );
    dialog.setContinueHandler([&continued] { ++continued; });
    dialog.setTurnActions([&regenerated] { ++regenerated; }, [&edited] { ++edited; });
    dialog.setContinueVisible(true);
    dialog.setTurnActionsVisible(true);
    TEST_CHECK(dialog.continueVisible());

    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);
    const auto press = [&](Button* button) {
      TEST_CHECK(button != nullptr);
      if (button == nullptr) {
        return;
      }
      dispatcher.setFocus(button->inputArea());
      dispatcher.keyEvent(XKB_KEY_space, ' ', 0, true, false);
    };
    press(findButtonByText(dialog, i18n::tr("ai.chat.continue")));
    press(findButtonByText(dialog, i18n::tr("ai.chat.regenerate")));
    press(findButtonByText(dialog, i18n::tr("ai.chat.edit-message")));
    TEST_CHECK(continued == 1);
    TEST_CHECK(regenerated == 1);
    TEST_CHECK(edited == 1);

    dialog.addPlanMessage({"Read a.txt", "Write b.txt"});
    press(findButtonByText(dialog, i18n::tr("ai.chat.plan.collapse")));
    TEST_CHECK(findButtonByText(dialog, i18n::tr("ai.chat.plan.expand")) != nullptr);

    const luciole::ai::AiAttachment attachment{
        .kind = luciole::ai::AiAttachmentKind::Text,
        .name = "notes.txt",
        .mimeType = "text/plain",
        .data = "hello preview body"
    };
    TEST_CHECK(dialog.addPendingAttachment(attachment));
    TEST_CHECK(
        hasLabelText(dialog, i18n::tr("ai.chat.upload-preview", "files", "notes.txt (18 B): hello preview body"))
    );
  }
} // namespace

int main() {
  try {
    KeybindMatcher::setMatcher(KeybindAction::Validate, [](std::uint32_t sym, std::uint32_t) {
      return sym == XKB_KEY_space || sym == XKB_KEY_Return;
    });
    testStopSendExclusiveAndSubmitWhileBusy();
    testHeaderProfileSelectAndIconButtons();
    testPendingAttachmentsAndPaste();
    testInputAndProfileEdges();
    testHistoryNavigation();
    testMessageAvatars();
    testSessionAndTranslateButtons();
    testInlineFilePicker();
    testTurnActionsAndPlanCollapse();
    std::println("ai panel dialog tests passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "{}", error.what());
    return 1;
  }
}
