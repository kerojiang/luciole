#pragma once

#include "ai/ai_types.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace luciole::ai {

  // Shared cancel state for a running script; cancelling kills the whole process group.
  struct AiExecutionHandle {
    std::atomic<bool> cancelled{false};
    std::atomic<int> pid{0};
    void cancel() noexcept;
  };

  // Writes the script to a private (0700) temporary file under /tmp, runs it in the working directory with an
  // argument vector (bash scriptPath / python3 scriptPath), enforces a timeout and cleans the file up afterwards.
  class AiExecutor {
  public:
    // `userConfirmed` must be true; a false value is refused without running anything.
    // Safety checking is repeated here so no caller can bypass it.
    static ExecutionResult executeBlocking(
        const AiConfig& config, const std::string& workingDirectory, const std::string& language,
        const std::string& script, bool dryRun, bool userConfirmed,
        const std::shared_ptr<AiExecutionHandle>& handle = {}
    );

    // Runs executeBlocking on a worker thread; `callback` runs on the main loop context.
    static std::shared_ptr<AiExecutionHandle> executeAsync(
        const AiConfig& config, const std::string& workingDirectory, const std::string& language,
        const std::string& script, bool dryRun, bool userConfirmed, std::function<void(ExecutionResult)> callback
    );

    // Deterministic dry-run rewrite for Bash: overrides mutating commands with reporting functions and
    // neutralizes output redirections. Exposed for tests.
    static std::string bashDryRunScript(const std::string& script);
  };

} // namespace luciole::ai
