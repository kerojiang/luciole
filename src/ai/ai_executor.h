#pragma once

#include "ai/ai_types.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace luciole::ai {

  // Shared cancel state for a running script; cancelling kills the whole process group.
  struct AiExecutionHandle {
    std::atomic<bool> cancelled{false};
    std::atomic<int> pid{0};
    void cancel() noexcept;
  };

  // Writes the script to a private (0700) temporary file under /tmp, runs it in the working directory with an
  // argument vector (bash scriptPath / python3 scriptPath) and cleans the file up afterwards. Scripts run until
  // they finish or the user cancels them; there is no automatic timeout.
  class AiExecutor {
  public:
    // The risk assessment is repeated here so no caller can bypass it: Blocked scripts are refused,
    // Risky scripts require userConfirmed, Safe scripts run without confirmation.
    static ExecutionResult executeBlocking(
        const std::string& workingDirectory, const std::string& language, const std::string& script, bool userConfirmed,
        const std::shared_ptr<AiExecutionHandle>& handle = {}
    );

    // Runs executeBlocking on a worker thread; `callback` runs on the main loop context.
    static std::shared_ptr<AiExecutionHandle> executeAsync(
        const std::string& workingDirectory, const std::string& language, const std::string& script, bool userConfirmed,
        std::function<void(ExecutionResult)> callback
    );
  };

} // namespace luciole::ai
