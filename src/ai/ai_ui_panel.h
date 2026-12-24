#pragma once

#include "ai/ai_types.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace luciole::ai {

  // Status shown as a coloured dot next to the panel title: green ready, yellow attention/busy, red error.
  enum class AiStatusLevel : std::uint8_t { Ready, Busy, Error };

  // UI contract for the AI chat panel. The real dialog is ui/dialogs/ai_panel_dialog.h; tests and alternative
  // front-ends can implement this interface without pulling in Wayland/OpenGL.
  class AiPanelView {
  public:
    virtual ~AiPanelView() = default;
    virtual void setContext(const std::string& directory, const std::vector<std::string>& selectedFiles) = 0;
    // `attachments` are the files/images the user attached to this message.
    virtual void addUserMessage(const std::string& text, const std::vector<AiAttachment>& attachments = {}) = 0;
    virtual void addAssistantMessage(const std::string& text) = 0;
    virtual void addToolMessage(const std::string& text, bool error = false) = 0;
    // Shown before a multi-step batch executes: the planned actions in order.
    virtual void addPlanMessage(const std::vector<std::string>& steps) { (void)steps; }
    virtual void addScriptMessage(const AiScriptResult& script, bool copied) = 0;
    virtual void addExecutionMessage(const ExecutionResult& result) = 0;
    virtual void setStatus(AiStatusLevel level) = 0;
    // hint is an optional status line shown next to the waiting indicator while busy.
    virtual void setBusy(bool busy, std::string_view hint = {}) = 0;
  };

} // namespace luciole::ai
