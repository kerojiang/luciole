#include "ai/ai_script_parser.h"
#include "test_check.h"

#include <print>
#include <string>

namespace {
  using luciole::ai::parseAiScriptResponse;

  bool contains(const std::string& text, std::string_view needle) {
    return text.find(needle) != std::string::npos;
  }

  void testPlainJson() {
    const auto parsed = parseAiScriptResponse(R"({
      "language": "bash",
      "script": "#!/usr/bin/env bash\nset -euo pipefail\nmv *.jpg images/",
      "explanation": "把 JPG 图片移动到 images 目录",
      "risk_level": "low"
    })");
    TEST_CHECK(parsed.has_value());
    TEST_CHECK(parsed->language == "bash");
    TEST_CHECK(contains(parsed->script, "mv *.jpg images/"));
    TEST_CHECK(parsed->explanation == "把 JPG 图片移动到 images 目录");
    TEST_CHECK(parsed->riskLevel == "low");
  }

  void testMarkdownJsonFence() {
    const auto parsed = parseAiScriptResponse(R"RESP(Here is the plan:
```json
{"language":"python","script":"import os\nprint(os.getcwd())","explanation":"show cwd","risk_level":"high"}
```
That is all.)RESP");
    TEST_CHECK(parsed.has_value());
    TEST_CHECK(parsed->language == "python");
    TEST_CHECK(contains(parsed->script, "import os"));
    TEST_CHECK(parsed->explanation == "show cwd");
    TEST_CHECK(parsed->riskLevel == "high");
  }

  void testBashAndPythonFences() {
    const auto bash = parseAiScriptResponse("```bash\necho hello\n```");
    TEST_CHECK(bash.has_value());
    TEST_CHECK(bash->language == "bash");
    TEST_CHECK(contains(bash->script, "echo hello"));
    TEST_CHECK(bash->riskLevel == "medium");

    const auto python = parseAiScriptResponse("```python\nprint('hi')\n```");
    TEST_CHECK(python.has_value());
    TEST_CHECK(python->language == "python");
    TEST_CHECK(contains(python->script, "print('hi')"));

    const auto sh = parseAiScriptResponse("```sh\nls -la\n```");
    TEST_CHECK(sh.has_value() && sh->language == "bash");
  }

  void testEmbeddedJson() {
    const auto parsed = parseAiScriptResponse(
        R"(Sure! {"language":"bash","script":"echo hi","explanation":"say hi","riskLevel":"HIGH"} Hope this helps.)"
    );
    TEST_CHECK(parsed.has_value());
    TEST_CHECK(parsed->language == "bash");
    TEST_CHECK(parsed->script == "echo hi");
    TEST_CHECK(parsed->riskLevel == "high");
  }

  void testLanguageNormalizationAndDefaults() {
    const auto normalized = parseAiScriptResponse(R"({"language":"Shell","script":"echo ok"})");
    TEST_CHECK(normalized.has_value());
    TEST_CHECK(normalized->language == "bash");
    TEST_CHECK(normalized->riskLevel == "medium");

    const auto missing = parseAiScriptResponse(R"({"script":"echo ok","risk_level":"strange"})");
    TEST_CHECK(missing.has_value());
    TEST_CHECK(missing->language == "bash");
    TEST_CHECK(missing->riskLevel == "medium");
  }

  void testErrors() {
    const auto empty = parseAiScriptResponse("   ");
    TEST_CHECK(!empty.has_value() && !empty.error().empty());

    const auto notJson = parseAiScriptResponse("I cannot help with that.");
    TEST_CHECK(!notJson.has_value());
    TEST_CHECK(contains(notJson.error(), "JSON"));

    const auto emptyScript = parseAiScriptResponse(R"({"language":"bash","script":"   ","explanation":"x"})");
    TEST_CHECK(!emptyScript.has_value());
    TEST_CHECK(!emptyScript.error().empty());

    const auto badLanguage = parseAiScriptResponse(R"({"language":"ruby","script":"puts 'hi'"})");
    TEST_CHECK(!badLanguage.has_value());
    TEST_CHECK(contains(badLanguage.error(), "ruby"));
  }
} // namespace

int main() {
  try {
    testPlainJson();
    testMarkdownJsonFence();
    testBashAndPythonFences();
    testEmbeddedJson();
    testLanguageNormalizationAndDefaults();
    testErrors();
    std::println("ai script parser checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai script parser test: {}", error.what());
    return 1;
  }
}
