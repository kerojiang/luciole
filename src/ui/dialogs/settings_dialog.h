#pragma once

#if LUCIOLE_WITH_AI
#include "ai/ai_types.h"
#endif
#include "config/settings.h"
#include "ui/controls/flex.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>

class Button;
class Input;
class InputArea;
class KeybindRecorder;
class Label;
class ScrollView;
class Select;

class SettingsDialog final : public Flex {
public:
#if LUCIOLE_WITH_AI
  SettingsDialog(
      std::function<void(luciole::OverrideEdit)> change, std::function<void()> reset, std::function<void()> close,
      std::function<void()> clearThumbnails, bool compositorSupportsSSD, luciole::ai::AiConfig aiConfig,
      std::function<bool(const luciole::ai::AiConfig&, std::string&)> saveAi
  );
#else
  SettingsDialog(
      std::function<void(luciole::OverrideEdit)> change, std::function<void()> reset, std::function<void()> close,
      std::function<void()> clearThumbnails, bool compositorSupportsSSD
  );
#endif
  ~SettingsDialog() override;
  void sync(
      const luciole::BrowserSettings& settings, const luciole::BrowserSettings& inherited, bool busy,
      const std::string& error, bool clearingThumbnails = false
  );
  void reveal(const Node* node);
  void setCompact(bool compact);
  // The search field and page list; initial keyboard focus goes to the search field.
  Node* navigation() const;
  InputArea* searchArea() const;

private:
  template <class T> using Choices = std::vector<std::pair<std::string, T>>;
  void selectPage(std::size_t selected);
  void section(const std::string& title, const std::string& glyph);
  // Starts a titled card on the current page; following rows go into it.
  void card(const std::string& title);
  template <class T>
  Select* addChoice(
      luciole::PreferenceKey<T> key, const std::string& title, const Choices<T>& choices,
      const std::string& subtitle = {}
  );
  void addToolbar();
  void addTerminal();
  void addGeneralPage();
  void addAppearancePage(bool compositorSupportsSSD);
  void addViewsPage();
  void addListColumnsPage();
  void addFilePickerPage();
  void addKeybinds();
  void addAiPage();
#if LUCIOLE_WITH_AI
  void addAiConnectionTest();
  void addAiTuningInputs();
  void addAiRow(const std::string& title, const std::string& subtitle, std::unique_ptr<Node> control);
  void addAiInput(
      const std::string& title, const std::string& subtitle, const std::string& placeholder, bool password,
      const std::function<std::string(const luciole::ai::AiConfig&)>& getter,
      std::function<void(luciole::ai::AiConfig&, const std::string&)> setter
  );
  void addAiToggle(
      const std::string& title, const std::string& subtitle,
      const std::function<bool(const luciole::ai::AiConfig&)>& getter,
      std::function<void(luciole::ai::AiConfig&, bool)> setter
  );
  bool updateAi(const std::function<void(luciole::ai::AiConfig&)>& mutate);
  // Pushes any pending text edits in the AI inputs into `m_ai`; false when validation/save failed.
  bool commitAiInputs();
  void syncAi();
#endif
  void syncKeybinds();
  void selectKeybindScope(std::size_t selected);
  void addBool(luciole::PreferenceKey<bool> key, const std::string& title, const std::string& subtitle = {});
  void addNumber(
      luciole::PreferenceKey<int> key, const std::string& title, const std::vector<int>& values,
      std::string suffix = "px", const std::string& subtitle = {}
  );
  // A 0 to `maximum` slider shown as a percentage. `onPreview` runs for every
  // value while the user drags, before the override is persisted on release.
  void addFraction(
      luciole::PreferenceKey<double> key, const std::string& title, double maximum, double step,
      const std::string& subtitle = {}, std::function<void(double)> onPreview = nullptr
  );
  template <class T>
  void addRow(
      luciole::PreferenceKey<T> key, const std::string& title, std::function<void(const T&)> show,
      std::unique_ptr<Node> control, const std::string& subtitle = {}
  );
  template <class T> void send(luciole::PreferenceKey<T> key, std::optional<T> value);
  // Makes `row` findable by its page, card, title and subtitle.
  void addSearchRow(Node* row, const std::string& title, const std::string& subtitle);
  void applySearch(const std::string& text);
  // Shows every row and card again and leaves search mode.
  void clearSearch();
  void setStatus(const std::string& text, bool error);
  // Reset asks for a second click; leaving the button or the page disarms it.
  void onResetClicked();
  void disarmReset();
  std::function<void(luciole::OverrideEdit)> m_change;
  std::function<void()> m_resetAll;
#if LUCIOLE_WITH_AI
  std::function<bool(const luciole::ai::AiConfig&, std::string&)> m_saveAi;
  luciole::ai::AiConfig m_ai;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
  Select* m_aiProfileSelect = nullptr;
  Button* m_aiProfileDelete = nullptr;
  std::vector<std::function<void()>> m_aiRows;
  std::vector<std::function<void(luciole::ai::AiConfig&)>> m_aiInputAppliers;
  // Last committed state of the selected profile: pressing "+" after editing fields copies the edits
  // into a new profile and restores this profile, so earlier profiles are never overwritten.
  std::optional<luciole::ai::AiProfile> m_aiProfileBase;
#endif
  luciole::BrowserSettings m_current;
  luciole::BrowserSettings m_inherited;
  Label* m_title = nullptr;
  Button* m_reset = nullptr;
  bool m_resetArmed = false;
  ScrollView* m_body = nullptr;
  Label* m_status = nullptr;
  std::string m_pendingStatus;
  bool m_pendingStatusError = false;
  Button* m_clearThumbnails = nullptr;
  Flex* m_navigation = nullptr;
  ScrollView* m_navigationScroll = nullptr;
  Flex* m_section = nullptr;
  Flex* m_currentCard = nullptr;
  std::string m_currentCardTitle;
  std::vector<Flex*> m_pages;
  std::vector<std::string> m_pageTitles;
  std::vector<Node*> m_pageHeadings;
  std::vector<Button*> m_navButtons;
  std::size_t m_selectedPage = 0;
  std::vector<Flex*> m_cards;
  std::vector<std::size_t> m_cardPages;
  struct SearchRow {
    Node* node = nullptr;
    Flex* card = nullptr;
    std::string text;
  };
  std::vector<SearchRow> m_searchRows;
  Input* m_search = nullptr;
  Label* m_noResults = nullptr;
  std::string m_query;
  struct KeybindSlotRow {
    KeybindRecorder* recorder = nullptr;
    Button* remove = nullptr;
    Flex* row = nullptr;
  };
  struct KeybindBlock {
    luciole::KeybindCommand command;
    std::vector<KeybindSlotRow> slots;
  };
  std::vector<KeybindBlock> m_keybindBlocks;
  std::vector<Flex*> m_keybindScopePages;
  Flex* m_keybindScopeBar = nullptr;
  std::size_t m_keybindScope = 0;
  // Shows m_current's value in a row's control.
  std::map<luciole::BrowserPreferenceId, std::function<void()>> m_rows;
};
