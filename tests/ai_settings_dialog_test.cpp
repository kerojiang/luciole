#include "ai/ai_config.h"
#include "config/settings.h"
#include "core/input/keybind_matcher.h"
#include "i18n/i18n.h"
#include "render/core/renderer.h"
#include "render/scene/input_dispatcher.h"
#include "test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/select.h"
#include "ui/dialogs/settings_dialog.h"

#include <algorithm>
#include <functional>
#include <print>
#include <string>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
  using luciole::ai::AiConfig;
  using luciole::ai::AiProfile;

  struct SaveRecorder {
    std::vector<AiConfig> calls;
    bool fail = false;
    std::string failMessage;

    std::function<bool(const AiConfig&, std::string&)> callback() {
      return [this](const AiConfig& config, std::string& error) {
        calls.push_back(config);
        if (fail) {
          error = failMessage;
          return false;
        }
        return true;
      };
    }
    const AiConfig& last() const { return calls.back(); }
  };

  AiConfig completeConfig() {
    return AiConfig{
        .enabled = true,
        .provider = "openai-compatible",
        .baseUrl = "https://a.example/v1",
        .apiKey = "sk-a",
        .model = "model-a",
        .timeoutSeconds = 60,
        .profiles = {},
        .activeProfile = {},
    };
  }

  AiConfig threeProfiles() {
    AiConfig config;
    config.enabled = true;
    config.profiles = {
        {.name = "a",
         .provider = "openai-compatible",
         .baseUrl = "https://a.example/v1",
         .apiKey = "sk-a",
         .model = "model-a",
         .timeoutSeconds = 45},
        {.name = "b",
         .provider = "openai-compatible",
         .baseUrl = "https://b.example/v1",
         .apiKey = "sk-b",
         .model = "model-b",
         .timeoutSeconds = 60},
        {.name = "c",
         .provider = "openai-compatible",
         .baseUrl = "https://c.example/v1",
         .apiKey = "sk-c",
         .model = "model-c",
         .timeoutSeconds = 90},
    };
    config.activeProfile = "b";
    TEST_CHECK(config.selectProfile("b"));
    return config;
  }

  template <class T> void walk(Node& node, const std::function<void(T*)>& visit) {
    if (auto* typed = dynamic_cast<T*>(&node)) {
      visit(typed);
    }
    for (const auto& child : node.children()) {
      walk<T>(*child, visit);
    }
  }

  bool hasLabelText(Node& root, const std::string& text) {
    bool found = false;
    walk<Label>(root, [&](Label* label) {
      if (label->visible() && !found && label->text() == text) {
        found = true;
      }
    });
    return found;
  }

  // Returns the control next to the AI settings row whose title label matches `title`.
  Node* rowControl(Node& root, const std::string& title) {
    Label* titleLabel = nullptr;
    walk<Label>(root, [&](Label* label) {
      if (titleLabel == nullptr && label->text() == title) {
        titleLabel = label;
      }
    });
    if (titleLabel == nullptr) {
      return nullptr;
    }
    Node* copy = titleLabel->parent();
    Node* row = copy != nullptr ? copy->parent() : nullptr;
    if (row == nullptr || row->children().size() < 2) {
      return nullptr;
    }
    return row->children().back().get();
  }

  Input* inputFor(Node& root, const char* titleKey) {
    auto* control = rowControl(root, i18n::tr(titleKey));
    return control != nullptr ? dynamic_cast<Input*>(control) : nullptr;
  }

  std::string tooltipOf(Button* button) {
    if (button == nullptr || button->inputArea() == nullptr) {
      return {};
    }
    const auto content = button->inputArea()->tooltipContent();
    const auto* text = std::get_if<std::string>(&content);
    return text != nullptr ? *text : std::string();
  }

  Button* buttonWithTooltip(Node& control, const std::string& tooltip) {
    Button* found = nullptr;
    walk<Button>(control, [&](Button* button) {
      if (found == nullptr && tooltipOf(button) == tooltip) {
        found = button;
      }
    });
    return found;
  }

  Select* profileSelect(Node& root) {
    auto* control = rowControl(root, i18n::tr("settings.ai.profiles.label"));
    Select* found = nullptr;
    if (control != nullptr) {
      walk<Select>(*control, [&](Select* select) {
        if (found == nullptr) {
          found = select;
        }
      });
    }
    return found;
  }

  Button* profileButton(Node& root, const char* tooltipKey) {
    auto* control = rowControl(root, i18n::tr("settings.ai.profiles.label"));
    return control != nullptr ? buttonWithTooltip(*control, i18n::tr(tooltipKey)) : nullptr;
  }

  void pressButton(InputDispatcher& dispatcher, Button* button) {
    TEST_CHECK(button != nullptr);
    TEST_CHECK(button->inputArea() != nullptr);
    TEST_CHECK(button->enabled());
    dispatcher.setFocus(button->inputArea());
    dispatcher.keyEvent(XKB_KEY_space, ' ', 0, true, false);
  }

  void setFields(Node& dialog, std::string_view baseUrl, std::string_view apiKey, std::string_view model) {
    auto* url = inputFor(dialog, "settings.ai.base-url.label");
    auto* key = inputFor(dialog, "settings.ai.api-key.label");
    auto* modelInput = inputFor(dialog, "settings.ai.model.label");
    TEST_CHECK(url != nullptr && key != nullptr && modelInput != nullptr);
    url->setValue(baseUrl);
    key->setValue(apiKey);
    modelInput->setValue(model);
  }

  void testFillThenPlusKeepsPreviousProfile() {
    SaveRecorder saver;
    SettingsDialog dialog(
        [](const luciole::OverrideEdit&) {}, [] {}, [] {}, [] {}, true, completeConfig(), saver.callback()
    );
    auto* select = profileSelect(dialog);
    auto* plus = profileButton(dialog, "settings.ai.profiles.add");
    auto* remove = profileButton(dialog, "settings.ai.profiles.remove");
    TEST_CHECK(select != nullptr && select->selectedIndex() == 0);
    TEST_CHECK(plus != nullptr && plus->enabled());
    TEST_CHECK(remove != nullptr && !remove->enabled());
    TEST_CHECK(inputFor(dialog, "settings.ai.base-url.label")->value() == "https://a.example/v1");
    TEST_CHECK(inputFor(dialog, "settings.ai.api-key.label")->value() == "sk-a");
    TEST_CHECK(inputFor(dialog, "settings.ai.model.label")->value() == "model-a");

    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);
    // Type complete new values, then press "+": the edits become a new profile and the old one is restored.
    setFields(dialog, "https://b.example/v1", "sk-b", "model-b");
    pressButton(dispatcher, plus);

    TEST_CHECK(saver.calls.size() == 2);
    const auto& saved = saver.last();
    TEST_CHECK(saved.profiles.size() == 2);
    TEST_CHECK(saved.profiles[0].name == "profile");
    TEST_CHECK(saved.profiles[0].baseUrl == "https://a.example/v1");
    TEST_CHECK(saved.profiles[0].apiKey == "sk-a");
    TEST_CHECK(saved.profiles[0].model == "model-a");
    TEST_CHECK(saved.profiles[1].name == "profile-2");
    TEST_CHECK(saved.profiles[1].baseUrl == "https://b.example/v1");
    TEST_CHECK(saved.profiles[1].apiKey == "sk-b");
    TEST_CHECK(saved.profiles[1].model == "model-b");
    TEST_CHECK(saved.activeProfileName() == "profile-2");
    TEST_CHECK(select->selectedIndex() == 1);
    TEST_CHECK(std::string(select->selectedText()).contains("profile-2"));
    TEST_CHECK(std::string(select->selectedText()).contains("model-b"));
    TEST_CHECK(remove->enabled());
    TEST_CHECK(inputFor(dialog, "settings.ai.base-url.label")->value() == "https://b.example/v1");

    // Deleting the active (second) profile falls back to the previous one, not always to the first.
    const std::size_t beforeDelete = saver.calls.size();
    pressButton(dispatcher, remove);
    TEST_CHECK(saver.calls.size() == beforeDelete + 1);
    const auto& afterDelete = saver.last();
    TEST_CHECK(afterDelete.profiles.size() == 1);
    TEST_CHECK(afterDelete.profiles[0].name == "profile");
    TEST_CHECK(afterDelete.profiles[0].model == "model-a");
    TEST_CHECK(afterDelete.activeProfileName() == "profile");
    TEST_CHECK(select->selectedIndex() == 0);
    TEST_CHECK(!remove->enabled());
    TEST_CHECK(inputFor(dialog, "settings.ai.model.label")->value() == "model-a");
  }

  void testBlankConfigFillsInPlaceThenAdds() {
    SaveRecorder saver;
    AiConfig blank; // Default placeholder: no model, no API key.
    SettingsDialog dialog([](const luciole::OverrideEdit&) {}, [] {}, [] {}, [] {}, true, blank, saver.callback());
    auto* select = profileSelect(dialog);
    auto* plus = profileButton(dialog, "settings.ai.profiles.add");
    auto* remove = profileButton(dialog, "settings.ai.profiles.remove");
    TEST_CHECK(plus != nullptr && select != nullptr && remove != nullptr);
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);

    setFields(dialog, "http://127.0.0.1:11434/v1", "sk-local", "qwen");
    pressButton(dispatcher, plus);
    // The incomplete placeholder is completed in place first; no duplicate is created yet.
    TEST_CHECK(saver.calls.size() == 1);
    TEST_CHECK(saver.last().profileList().size() == 1);
    TEST_CHECK(saver.last().currentProfile().model == "qwen");
    TEST_CHECK(saver.last().currentProfile().apiKey == "sk-local");
    TEST_CHECK(!remove->enabled());

    setFields(dialog, "http://127.0.0.1:11434/v1", "sk-local", "qwen-coder");
    pressButton(dispatcher, plus);
    TEST_CHECK(saver.calls.size() == 3);
    const auto& saved = saver.last();
    TEST_CHECK(saved.profiles.size() == 2);
    TEST_CHECK(saved.profiles[0].name == "profile");
    TEST_CHECK(saved.profiles[0].model == "qwen");
    TEST_CHECK(saved.profiles[1].name == "profile-2");
    TEST_CHECK(saved.profiles[1].model == "qwen-coder");
    TEST_CHECK(saved.activeProfileName() == "profile-2");
    TEST_CHECK(select->selectedIndex() == 1);
    TEST_CHECK(remove->enabled());
  }

  void testValidationBlocksSaveAndKeepsInput() {
    SaveRecorder saver;
    SettingsDialog dialog(
        [](const luciole::OverrideEdit&) {}, [] {}, [] {}, [] {}, true, completeConfig(), saver.callback()
    );
    auto* plus = profileButton(dialog, "settings.ai.profiles.add");
    TEST_CHECK(plus != nullptr);
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);

    struct Case {
      std::string_view url;
      std::string_view key;
      std::string_view model;
      const char* errorKey;
    };
    const std::vector<Case> cases{
        {"", "sk-a", "model-a", "settings.ai.error.base-url"},
        {"ftp://bad.example/v1", "sk-a", "model-a", "settings.ai.error.base-url-format"},
        {"https://a.example/v1", "", "model-a", "settings.ai.error.api-key"},
        {"https://a.example/v1", "sk a", "model-a", "settings.ai.error.api-key-format"},
        {"https://a.example/v1", "sk-a", "", "settings.ai.error.model"},
        {"https://a.example/v1", "sk-a", "mo\ndel", "settings.ai.error.model-format"},
    };
    for (const auto& item : cases) {
      const std::size_t before = saver.calls.size();
      setFields(dialog, item.url, item.key, item.model);
      pressButton(dispatcher, plus);
      TEST_CHECK(saver.calls.size() == before);
      TEST_CHECK(hasLabelText(dialog, i18n::tr(item.errorKey)));
      // The invalid text stays on screen so the user can correct it.
      TEST_CHECK(inputFor(dialog, "settings.ai.base-url.label")->value() == item.url);
      TEST_CHECK(inputFor(dialog, "settings.ai.api-key.label")->value() == item.key);
      TEST_CHECK(inputFor(dialog, "settings.ai.model.label")->value() == item.model);
    }

    // A save failure surfaces its detail and restores the last valid values.
    setFields(dialog, "https://b.example/v1", "sk-b", "model-b");
    saver.fail = true;
    saver.failMessage = "disk full";
    const std::size_t before = saver.calls.size();
    pressButton(dispatcher, plus);
    TEST_CHECK(saver.calls.size() == before + 1);
    TEST_CHECK(hasLabelText(dialog, i18n::tr("settings.ai.error.save", "detail", "disk full")));

    // After clearing the failure, retyping the values saves them as a new profile normally.
    saver.fail = false;
    setFields(dialog, "https://b.example/v1", "sk-b", "model-b");
    pressButton(dispatcher, plus);
    TEST_CHECK(saver.calls.size() == before + 3);
    TEST_CHECK(saver.last().profiles.size() == 2);
    TEST_CHECK(saver.last().profiles[0].model == "model-a");
    TEST_CHECK(saver.last().profiles[1].model == "model-b");
    TEST_CHECK(hasLabelText(dialog, i18n::tr("settings.ai.saved")));
  }

  void testDeleteSelectionWalksNeighbours() {
    SaveRecorder saver;
    SettingsDialog dialog(
        [](const luciole::OverrideEdit&) {}, [] {}, [] {}, [] {}, true, threeProfiles(), saver.callback()
    );
    auto* select = profileSelect(dialog);
    auto* remove = profileButton(dialog, "settings.ai.profiles.remove");
    TEST_CHECK(select != nullptr && remove != nullptr && remove->enabled());
    TEST_CHECK(select->selectedIndex() == 1);
    TEST_CHECK(std::string(select->selectedText()).contains('b'));
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&dialog);

    // Delete "b" (middle) -> selects "c" (same index), still not the first entry.
    pressButton(dispatcher, remove);
    TEST_CHECK(saver.last().profiles.size() == 2);
    TEST_CHECK(saver.last().activeProfileName() == "c");
    TEST_CHECK(select->selectedIndex() == 1);
    TEST_CHECK(std::string(select->selectedText()).contains('c'));

    // Delete "c" (last) -> falls back to previous "a".
    pressButton(dispatcher, remove);
    TEST_CHECK(saver.last().profiles.size() == 1);
    TEST_CHECK(saver.last().activeProfileName() == "a");
    TEST_CHECK(select->selectedIndex() == 0);
    TEST_CHECK(std::string(select->selectedText()).contains('a'));
    TEST_CHECK(!remove->enabled());

    // A disabled delete button ignores the key press.
    const std::size_t before = saver.calls.size();
    dispatcher.setFocus(remove->inputArea());
    dispatcher.keyEvent(XKB_KEY_space, ' ', 0, true, false);
    TEST_CHECK(saver.calls.size() == before);
  }

  void testProfileSwitchCommitsAndValidates() {
    AiConfig config;
    config.enabled = true;
    config.profiles = {
        {.name = "first",
         .provider = "openai-compatible",
         .baseUrl = "https://first.example/v1",
         .apiKey = "sk-1",
         .model = "model-1",
         .timeoutSeconds = 30},
        {.name = "second",
         .provider = "openai-compatible",
         .baseUrl = "https://second.example/v1",
         .apiKey = "sk-2",
         .model = "model-2",
         .timeoutSeconds = 60},
    };
    config.activeProfile = "first";
    TEST_CHECK(config.selectProfile("first"));

    SaveRecorder saver;
    SettingsDialog dialog([](const luciole::OverrideEdit&) {}, [] {}, [] {}, [] {}, true, config, saver.callback());
    auto* select = profileSelect(dialog);
    TEST_CHECK(select != nullptr && select->selectedIndex() == 0);

    // Edited fields on the current profile are committed before switching to another profile.
    setFields(dialog, "https://first.example/v2", "sk-1b", "model-1b");
    const std::size_t beforeSwitch = saver.calls.size();
    select->setSelectedIndex(1);
    TEST_CHECK(saver.calls.size() == beforeSwitch + 2);
    const auto& switched = saver.last();
    TEST_CHECK(switched.activeProfileName() == "second");
    TEST_CHECK(switched.profiles.size() == 2);
    TEST_CHECK(switched.profiles[0].model == "model-1b");
    TEST_CHECK(switched.profiles[0].apiKey == "sk-1b");
    TEST_CHECK(switched.profiles[1].model == "model-2");
    TEST_CHECK(select->selectedIndex() == 1);
    TEST_CHECK(inputFor(dialog, "settings.ai.model.label")->value() == "model-2");

    // An invalid edit blocks switching; the selection snaps back and the typed text stays.
    setFields(dialog, "https://second.example/v1", "sk-2", "");
    const std::size_t beforeBlocked = saver.calls.size();
    select->setSelectedIndex(0);
    TEST_CHECK(saver.calls.size() == beforeBlocked);
    TEST_CHECK(select->selectedIndex() == 1);
    TEST_CHECK(hasLabelText(dialog, i18n::tr("settings.ai.error.model")));
    TEST_CHECK(inputFor(dialog, "settings.ai.model.label")->value().empty());
  }

  class MetricsRenderer final : public Renderer {
  public:
    std::uint64_t generation = 0;
    std::uint64_t textMetricsGeneration() const noexcept override { return generation; }
    TextMetrics measureText(
        std::string_view text, float size, const TextFont&, float width, int, TextAlign, TextEllipsize, bool
    ) override {
      const float natural = static_cast<float>(text.size()) * size * 0.6F;
      return {
          .width = width > 0 ? std::min(width, natural) : natural, .bottom = size, .capHeight = size, .lineCount = 1
      };
    }
    TextMetrics measureFont(float size, const TextFont&) override { return {.bottom = size, .capHeight = size}; }
    TextMetrics measureGlyph(char32_t, float size) override { return {.width = size, .bottom = size}; }
    void measureTextCursorStops(
        std::string_view, float, const std::vector<std::size_t>&, std::vector<float>&, const TextFont&
    ) override {}
    void measureTextCursorStopsWrapped(
        std::string_view, float, const std::vector<std::size_t>&, float, std::vector<TextCursorStop>&, const TextFont&
    ) override {}
    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return 1.0F; }
  };

  void testSelectRespectsMaxWidth() {
    MetricsRenderer renderer;
    Select select;
    select.setMinWidth(280.0F);
    select.setMaxWidth(280.0F);
    select.setOptions({"profile-2 · backend: OpenAI compatible · model: a-very-long-model-name-that-keeps-going"});
    const auto measured = select.measure(renderer, LayoutConstraints::unconstrained());
    TEST_CHECK(measured.width <= 280.0F);
    TEST_CHECK(measured.width >= 280.0F);

    // Without a max width a long option still sizes intrinsically (no regression for free-standing selects).
    Select free;
    free.setOptions({"profile-2 · backend: OpenAI compatible · model: a-very-long-model-name-that-keeps-going"});
    const auto freeMeasured = free.measure(renderer, LayoutConstraints::unconstrained());
    TEST_CHECK(freeMeasured.width > 280.0F);
  }
} // namespace

int main() {
  try {
    KeybindMatcher::setMatcher(KeybindAction::Validate, [](std::uint32_t sym, std::uint32_t) {
      return sym == XKB_KEY_space || sym == XKB_KEY_Return;
    });
    testFillThenPlusKeepsPreviousProfile();
    testBlankConfigFillsInPlaceThenAdds();
    testValidationBlocksSaveAndKeepsInput();
    testDeleteSelectionWalksNeighbours();
    testProfileSwitchCommitsAndValidates();
    testSelectRespectsMaxWidth();
    std::println("ai settings dialog tests passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai settings dialog test: {}", error.what());
    return 1;
  }
}
