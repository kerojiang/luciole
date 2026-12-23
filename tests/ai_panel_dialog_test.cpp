#include "test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/input.h"
#include "ui/dialogs/ai_panel_dialog.h"

#include <print>
#include <string>
#include <vector>

namespace {
  void testStopSendExclusiveAndSubmitWhileBusy() {
    std::vector<std::string> sent;
    AiPanelDialog dialog([&](const std::string& text) { sent.push_back(text); }, [] {}, [] {}, [] {}, [] {});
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
} // namespace

int main() {
  try {
    testStopSendExclusiveAndSubmitWhileBusy();
    std::println("ai panel dialog tests passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "{}", error.what());
    return 1;
  }
}
