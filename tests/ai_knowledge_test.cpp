#include "ai/ai_knowledge.h"
#include "test_check.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <unistd.h>

namespace {
  void testTerms() {
    const auto terms = luciole::ai::aiKnowledgeTerms("Hello world 中文测试");
    TEST_CHECK(std::ranges::find(terms, "hello") != terms.end());
    TEST_CHECK(std::ranges::find(terms, "world") != terms.end());
    TEST_CHECK(std::ranges::find(terms, "中文") != terms.end());
    TEST_CHECK(std::ranges::find(terms, "文测") != terms.end());
    TEST_CHECK(std::ranges::find(terms, "测试") != terms.end());
    TEST_CHECK(luciole::ai::aiKnowledgeTerms("").empty());
  }

  void testIndexAndQuery() {
    const auto root =
        std::filesystem::temp_directory_path() / ("luciole-ai-knowledge-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / ".hidden");
    {
      std::ofstream out((root / "build.md").string());
      out << "# Meson build\nRun meson compile -C build to build the project.\n";
    }
    {
      std::ofstream out((root / "notes.txt").string());
      out << "DuckDB SQL notes for analytics queries.\n";
    }
    {
      std::ofstream out((root / ".hidden" / "secret.txt").string());
      out << "meson compile secret\n";
    }

    luciole::ai::AiKnowledgeIndex index;
    index.rebuild({root.string()});
    TEST_CHECK(index.chunkCount() == 2);

    const auto matched = index.contextFor("meson compile");
    TEST_CHECK(matched.contains("build.md"));
    TEST_CHECK(matched.contains("meson compile -C build"));
    TEST_CHECK(!matched.contains("DuckDB SQL"));
    TEST_CHECK(!matched.contains("secret.txt"));
    TEST_CHECK(index.contextFor("").empty());
    TEST_CHECK(index.contextFor("nonexistentkeyword").empty());
    std::filesystem::remove_all(root);
  }
} // namespace

int main() {
  try {
    testTerms();
    testIndexAndQuery();
    std::println("ai knowledge checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai knowledge test: {}", error.what());
    return 1;
  }
}
