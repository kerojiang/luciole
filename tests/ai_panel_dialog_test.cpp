#include "test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/select.h"
#include "ui/dialogs/ai_panel_dialog.h"

#include <print>
#include <string>
#include <vector>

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
    TEST_CHECK(!dialog.sendButton()->visible());
    TEST_CHECK(dialog.stopButton()->visible());
    TEST_CHECK(dialog.stopButton()->enabled());
    TEST_CHECK(dialog.instructionInput()->enabled());

    // Enter while busy submits the new message and lets the controller interrupt the active turn.
    dialog.setInstruction("stop and do something else", false);
    dialog.submitInput();
    TEST_CHECK(sent.size() == 1);
    TEST_CHECK(sent.front() == "stop and do something else");
    TEST_CHECK(dialog.instructionInput()->value().empty());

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
} // namespace

int main() {
  try {
    testStopSendExclusiveAndSubmitWhileBusy();
    testHeaderProfileSelectAndIconButtons();
    testPendingAttachmentsAndPaste();
    testInputAndProfileEdges();
    std::println("ai panel dialog tests passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "{}", error.what());
    return 1;
  }
}
