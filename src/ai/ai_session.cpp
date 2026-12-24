#include "ai/ai_session.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <glib.h>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

namespace luciole::ai {
  namespace {
    using Json = nlohmann::json;
    constexpr std::size_t kMaxSessionFileBytes = 16 * 1024 * 1024;

    std::string sanitizedUtf8(std::string_view text) {
      if (g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
        return std::string(text);
      }
      gchar* valid = g_utf8_make_valid(text.data(), static_cast<gssize>(text.size()));
      std::string result = valid != nullptr ? std::string(valid) : std::string();
      g_free(valid);
      return result;
    }

    std::string_view attachmentKindName(AiAttachmentKind kind) {
      return kind == AiAttachmentKind::Image ? "image" : "text";
    }

    Json attachmentToJson(const AiAttachment& attachment) {
      return Json{
          {"kind", std::string(attachmentKindName(attachment.kind))},
          {"name", attachment.name},
          {"mime", attachment.mimeType},
          {"data", attachment.data},
      };
    }

    Json messageToJson(const AiMessage& message) {
      Json entry{
          {"role", message.role},
          {"content", message.content},
      };
      if (!message.displayContent.empty()) {
        entry["displayContent"] = message.displayContent;
      }
      if (!message.attachments.empty()) {
        Json attachments = Json::array();
        for (const auto& attachment : message.attachments) {
          attachments.push_back(attachmentToJson(attachment));
        }
        entry["attachments"] = std::move(attachments);
      }
      if (!message.toolCalls.empty()) {
        Json calls = Json::array();
        for (const auto& call : message.toolCalls) {
          calls.push_back(Json{{"id", call.id}, {"name", call.name}, {"arguments", call.arguments}});
        }
        entry["toolCalls"] = std::move(calls);
      }
      if (!message.toolCallId.empty()) {
        entry["toolCallId"] = message.toolCallId;
      }
      return entry;
    }

    AiMessage messageFromJson(const Json& entry) {
      AiMessage message;
      if (!entry.is_object()) {
        return message;
      }
      if (const auto role = entry.find("role"); role != entry.end() && role->is_string()) {
        message.role = role->get<std::string>();
      }
      if (const auto content = entry.find("content"); content != entry.end() && content->is_string()) {
        message.content = content->get<std::string>();
      }
      if (const auto display = entry.find("displayContent"); display != entry.end() && display->is_string()) {
        message.displayContent = display->get<std::string>();
      }
      if (const auto attachments = entry.find("attachments"); attachments != entry.end() && attachments->is_array()) {
        for (const auto& item : *attachments) {
          if (!item.is_object()) {
            continue;
          }
          AiAttachment attachment;
          if (const auto kind = item.find("kind"); kind != item.end() && kind->is_string()) {
            attachment.kind = kind->get<std::string>() == "image" ? AiAttachmentKind::Image : AiAttachmentKind::Text;
          }
          if (const auto name = item.find("name"); name != item.end() && name->is_string()) {
            attachment.name = name->get<std::string>();
          }
          if (const auto mime = item.find("mime"); mime != item.end() && mime->is_string()) {
            attachment.mimeType = mime->get<std::string>();
          }
          if (const auto data = item.find("data"); data != item.end() && data->is_string()) {
            attachment.data = data->get<std::string>();
          }
          message.attachments.push_back(std::move(attachment));
        }
      }
      if (const auto calls = entry.find("toolCalls"); calls != entry.end() && calls->is_array()) {
        for (const auto& item : *calls) {
          if (!item.is_object()) {
            continue;
          }
          AiToolCall call;
          if (const auto id = item.find("id"); id != item.end() && id->is_string()) {
            call.id = id->get<std::string>();
          }
          if (const auto name = item.find("name"); name != item.end() && name->is_string()) {
            call.name = name->get<std::string>();
          }
          if (const auto arguments = item.find("arguments"); arguments != item.end() && arguments->is_string()) {
            call.arguments = arguments->get<std::string>();
          }
          message.toolCalls.push_back(std::move(call));
        }
      }
      if (const auto callId = entry.find("toolCallId"); callId != entry.end() && callId->is_string()) {
        message.toolCallId = callId->get<std::string>();
      }
      return message;
    }

  } // namespace

  std::filesystem::path aiSessionsDirectory() {
    return std::filesystem::path(g_get_user_config_dir()) / "luciole" / "ai-sessions";
  }

  std::filesystem::path aiSessionFilePath(const std::string& workingDirectory, const std::filesystem::path& directory) {
    gchar* checksum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, workingDirectory.c_str(), -1);
    std::string key = checksum != nullptr ? std::string(checksum, 16) : std::string("default");
    g_free(checksum);
    return directory / (key + ".json");
  }

  std::string serializeAiSessions(const std::vector<AiSession>& sessions) {
    Json root{{"version", 1}, {"sessions", Json::array()}};
    for (const auto& session : sessions) {
      Json messages = Json::array();
      for (const auto& message : session.messages) {
        messages.push_back(messageToJson(message));
      }
      root["sessions"].push_back(
          Json{
              {"id", session.id},
              {"title", session.title},
              {"updatedAt", session.updatedAt},
              {"messages", std::move(messages)},
          }
      );
    }
    std::string dumped = root.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    if (dumped.size() <= kMaxSessionFileBytes) {
      return dumped;
    }
    // Drop images from the oldest sessions first, then trim oldest sessions if still too large.
    Json trimmed = root;
    for (auto& session : trimmed["sessions"]) {
      for (auto& message : session["messages"]) {
        if (message.contains("attachments")) {
          for (auto& attachment : message["attachments"]) {
            if (attachment.value("kind", std::string()) == "image") {
              attachment["data"] = "";
            }
          }
        }
      }
      dumped = trimmed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      if (dumped.size() <= kMaxSessionFileBytes) {
        return dumped;
      }
    }
    while (trimmed["sessions"].size() > 1) {
      trimmed["sessions"].erase(trimmed["sessions"].begin());
      dumped = trimmed.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      if (dumped.size() <= kMaxSessionFileBytes) {
        return dumped;
      }
    }
    return dumped;
  }

  std::vector<AiSession> parseAiSessions(std::string_view text) {
    std::vector<AiSession> sessions;
    const Json parsed = Json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      return sessions;
    }
    const auto entries = parsed.find("sessions");
    if (entries == parsed.end() || !entries->is_array()) {
      return sessions;
    }
    for (const auto& entry : *entries) {
      if (!entry.is_object()) {
        continue;
      }
      AiSession session;
      if (const auto id = entry.find("id"); id != entry.end() && id->is_string()) {
        session.id = id->get<std::string>();
      }
      if (session.id.empty()) {
        session.id = newAiSessionId();
      }
      if (const auto title = entry.find("title"); title != entry.end() && title->is_string()) {
        session.title = title->get<std::string>();
      }
      if (const auto updated = entry.find("updatedAt"); updated != entry.end() && updated->is_number_integer()) {
        session.updatedAt = updated->get<std::int64_t>();
      }
      if (const auto messages = entry.find("messages"); messages != entry.end() && messages->is_array()) {
        for (const auto& message : *messages) {
          session.messages.push_back(messageFromJson(message));
        }
      }
      sessions.push_back(std::move(session));
    }
    return sessions;
  }

  std::vector<AiSession>
  loadAiSessionsForDirectory(const std::string& workingDirectory, const std::filesystem::path& directory) {
    const auto path = aiSessionFilePath(workingDirectory, directory);
    gchar* contents = nullptr;
    gsize length = 0;
    if (!g_file_get_contents(path.c_str(), &contents, &length, nullptr)) {
      return {};
    }
    std::string text(contents, length);
    g_free(contents);
    auto sessions = parseAiSessions(text);
    std::ranges::sort(sessions, [](const AiSession& left, const AiSession& right) {
      return left.updatedAt > right.updatedAt;
    });
    return sessions;
  }

  bool saveAiSessionsForDirectory(
      const std::string& workingDirectory, const std::vector<AiSession>& sessions,
      const std::filesystem::path& directory
  ) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
      return false;
    }
    const std::string content = serializeAiSessions(sessions);
    const auto path = aiSessionFilePath(workingDirectory, directory);
    GError* error = nullptr;
    const gboolean ok = g_file_set_contents(path.c_str(), content.data(), static_cast<gssize>(content.size()), &error);
    if (error != nullptr) {
      g_error_free(error);
    }
    return ok == TRUE;
  }

  std::string aiSessionToMarkdown(const AiSession& session) {
    std::string markdown;
    markdown += "# ";
    markdown += session.title.empty() ? i18n::tr("ai.session.untitled") : session.title;
    markdown += "\n\n";
    for (const auto& message : session.messages) {
      if (message.role == "user") {
        markdown += "## ";
        markdown += i18n::tr("ai.session.role-user");
        markdown += "\n\n";
      } else if (message.role == "assistant") {
        markdown += "## ";
        markdown += i18n::tr("ai.session.role-assistant");
        markdown += "\n\n";
      } else if (message.role == "tool") {
        markdown += "## ";
        markdown += i18n::tr("ai.session.role-tool");
        markdown += "\n\n";
      } else {
        continue;
      }
      for (const auto& attachment : message.attachments) {
        markdown += "> ";
        markdown += i18n::tr("ai.session.attachment", "name", sanitizedUtf8(attachment.name));
        markdown += "\n\n";
      }
      for (const auto& call : message.toolCalls) {
        markdown += "- `";
        markdown += call.name;
        markdown += "` ";
        markdown += call.arguments;
        markdown += '\n';
      }
      if (!message.toolCalls.empty()) {
        markdown += '\n';
      }
      markdown += sanitizedUtf8(aiUserVisibleText(message));
      markdown += "\n\n";
    }
    return markdown;
  }

  std::string aiSessionNeighbourId(const std::vector<AiSession>& sessions, const std::string& id) {
    const auto current = std::ranges::find(sessions, id, &AiSession::id);
    if (current == sessions.end() || sessions.size() <= 1) {
      return {};
    }
    const std::size_t index = static_cast<std::size_t>(current - sessions.begin());
    const std::size_t neighbour = index + 1 < sessions.size() ? index + 1 : index - 1;
    return sessions[neighbour].id;
  }

  std::string aiSessionTitle(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
      text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
      text.remove_suffix(1);
    }
    if (text.empty()) {
      return {};
    }
    std::string title(text.substr(0, 80));
    title = sanitizedUtf8(title);
    if (title.size() > 60) {
      title.resize(60);
      title = sanitizedUtf8(title);
      title += "…";
    }
    return title;
  }

  std::string aiUserVisibleText(const AiMessage& message) {
    if (!message.displayContent.empty()) {
      return message.displayContent;
    }
    const std::string prefix = i18n::tr("ai.chat.translate-prompt", "text", "");
    if (prefix.empty() || !message.content.starts_with(prefix)) {
      return message.content;
    }
    std::string_view rest = std::string_view(message.content).substr(prefix.size());
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) {
      rest.remove_prefix(1);
    }
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.back()))) {
      rest.remove_suffix(1);
    }
    return std::string(rest);
  }

  std::string newAiSessionId() {
    gchar* uuid = g_uuid_string_random();
    std::string id = uuid != nullptr ? std::string(uuid) : std::string();
    g_free(uuid);
    return id;
  }

} // namespace luciole::ai
