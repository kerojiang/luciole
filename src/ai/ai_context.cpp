#include "ai/ai_context.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace luciole::ai {
  namespace {
    constexpr std::size_t kMessageOverheadTokens = 8;
    constexpr std::size_t kImageTokens = 1000;
    constexpr std::size_t kMinimumBudget = 512;
  } // namespace

  std::size_t estimateAiTokens(std::string_view text) {
    std::size_t tokens = 0;
    std::size_t asciiRun = 0;
    for (const char raw : text) {
      const auto byte = static_cast<unsigned char>(raw);
      if (byte < 0x80) {
        ++asciiRun;
        if (asciiRun == 4) {
          ++tokens;
          asciiRun = 0;
        }
        continue;
      }
      if ((byte & 0xC0) != 0x80) {
        ++tokens;
      }
    }
    tokens += (asciiRun + 3) / 4;
    return tokens;
  }

  std::size_t estimateAiMessageTokens(const AiMessage& message) {
    std::size_t tokens = kMessageOverheadTokens + estimateAiTokens(message.content);
    for (const auto& attachment : message.attachments) {
      if (attachment.kind == AiAttachmentKind::Image) {
        tokens += kImageTokens;
      } else {
        tokens += estimateAiTokens(attachment.data) + estimateAiTokens(attachment.name);
      }
    }
    for (const auto& call : message.toolCalls) {
      tokens += estimateAiTokens(call.name) + estimateAiTokens(call.arguments) + kMessageOverheadTokens;
    }
    return tokens;
  }

  std::vector<AiMessage> buildBudgetedHistory(
      const std::vector<AiMessage>& history, std::size_t budgetTokens, std::string_view systemPrompt,
      std::size_t* droppedCount
  ) {
    if (droppedCount != nullptr) {
      *droppedCount = 0;
    }
    if (history.empty()) {
      return {};
    }
    const std::size_t systemTokens = estimateAiTokens(systemPrompt) + kMessageOverheadTokens;
    const std::size_t available =
        budgetTokens > systemTokens + kMinimumBudget ? budgetTokens - systemTokens : kMinimumBudget;

    std::vector<AiMessage> kept;
    std::size_t used = 0;
    bool keepGroup = false;
    for (std::size_t index = history.size(); index-- > 0;) {
      const auto& message = history[index];
      const std::size_t cost = estimateAiMessageTokens(message);
      const bool mustKeep = kept.empty() || keepGroup || message.role == "tool";
      if (!mustKeep && used + cost > available) {
        break;
      }
      used += cost;
      kept.push_back(message);
      if (message.role == "assistant" && !message.toolCalls.empty()) {
        keepGroup = false;
      } else if (message.role == "tool") {
        keepGroup = true;
      }
    }
    std::ranges::reverse(kept);
    if (droppedCount != nullptr) {
      *droppedCount = history.size() - kept.size();
    }
    return kept;
  }

} // namespace luciole::ai
