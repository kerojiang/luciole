#include "ai/ai_executor.h"

#include "ai/ai_safety_checker.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <glib.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace luciole::ai {
  namespace {
    constexpr std::size_t kMaxOutputBytes = 512 * 1024;
    constexpr int kPollIntervalMs = 20;

    std::string sanitizedUtf8(std::string_view text) {
      if (g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
        return std::string(text);
      }
      gchar* valid = g_utf8_make_valid(text.data(), static_cast<gssize>(text.size()));
      std::string result = valid != nullptr ? std::string(valid) : std::string();
      g_free(valid);
      return result;
    }

    ExecutionResult failure(std::string message, int code = -1) {
      ExecutionResult result;
      result.exitCode = code;
      result.stderrText = std::move(message);
      return result;
    }

    std::string joinErrors(const std::vector<std::string>& errors) {
      std::string out;
      for (const auto& error : errors) {
        if (!out.empty()) {
          out += '\n';
        }
        out += error;
      }
      return out;
    }

    struct TempScript {
      std::string path;
      ~TempScript() {
        if (!path.empty()) {
          (void)::unlink(path.c_str());
        }
      }
    };

    bool writeAll(int fd, const std::string& content) {
      std::size_t written = 0;
      while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          return false;
        }
        written += static_cast<std::size_t>(n);
      }
      return true;
    }

    struct OutputSink {
      std::string out;
      std::string err;
      bool outTruncated = false;
      bool errTruncated = false;
    };

    void readInto(int fd, std::string& target, bool& truncated) {
      std::array<char, 16384> buffer{};
      while (true) {
        const ssize_t n = ::read(fd, buffer.data(), buffer.size());
        if (n > 0) {
          const auto chunk = static_cast<std::size_t>(n);
          if (target.size() < kMaxOutputBytes) {
            const std::size_t room = kMaxOutputBytes - target.size();
            target.append(buffer.data(), std::min(room, chunk));
            if (chunk > room) {
              truncated = true;
            }
          } else {
            truncated = true;
          }
          continue;
        }
        if (n < 0 && errno == EINTR) {
          continue;
        }
        break;
      }
    }

    ExecutionResult runProcess(
        const std::vector<std::string>& argv, const std::string& cwd, const std::shared_ptr<AiExecutionHandle>& handle
    ) {
      if (argv.empty()) {
        return failure("empty command");
      }
      std::vector<char*> rawArgv;
      rawArgv.reserve(argv.size() + 1);
      for (const auto& arg : argv) {
        rawArgv.push_back(const_cast<char*>(arg.c_str()));
      }
      rawArgv.push_back(nullptr);

      int outPipe[2] = {-1, -1};
      int errPipe[2] = {-1, -1};
      if (::pipe2(outPipe, O_CLOEXEC) != 0 || ::pipe2(errPipe, O_CLOEXEC) != 0) {
        if (outPipe[0] >= 0) {
          ::close(outPipe[0]);
          ::close(outPipe[1]);
        }
        return failure(i18n::tr("ai.error.exec-failed", "detail", std::strerror(errno)));
      }
      const pid_t pid = ::fork();
      if (pid < 0) {
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        return failure(i18n::tr("ai.error.exec-failed", "detail", std::strerror(errno)));
      }
      if (pid == 0) {
        (void)::setpgid(0, 0);
        if (::chdir(cwd.c_str()) != 0) {
          ::_exit(126);
        }
        (void)::dup2(outPipe[1], STDOUT_FILENO);
        (void)::dup2(errPipe[1], STDERR_FILENO);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        ::execvp(rawArgv[0], rawArgv.data());
        ::_exit(127);
      }
      (void)::setpgid(pid, pid);
      ::close(outPipe[1]);
      ::close(errPipe[1]);
      (void)::fcntl(outPipe[0], F_SETFL, O_NONBLOCK);
      (void)::fcntl(errPipe[0], F_SETFL, O_NONBLOCK);
      if (handle) {
        handle->pid.store(pid, std::memory_order_relaxed);
      }

      OutputSink output;
      bool outOpen = true;
      bool errOpen = true;
      bool exited = false;
      int status = 0;
      int exitCode = -1;
      const auto killGroup = [&] {
        (void)::kill(-pid, SIGKILL);
        (void)::kill(pid, SIGKILL);
      };
      while (true) {
        const bool cancelled = handle && handle->cancelled.load(std::memory_order_relaxed);
        if (cancelled) {
          killGroup();
        }
        std::array<pollfd, 2> fds{};
        nfds_t count = 0;
        if (outOpen) {
          fds[count++] = {.fd = outPipe[0], .events = POLLIN, .revents = 0};
        }
        if (errOpen) {
          fds[count++] = {.fd = errPipe[0], .events = POLLIN, .revents = 0};
        }
        if (count > 0) {
          (void)::poll(fds.data(), count, kPollIntervalMs);
          for (nfds_t index = 0; index < count; ++index) {
            if (fds[index].revents == 0) {
              continue;
            }
            if (fds[index].fd == outPipe[0]) {
              readInto(outPipe[0], output.out, output.outTruncated);
              if ((fds[index].revents & (POLLHUP | POLLERR)) != 0 && (fds[index].revents & POLLIN) == 0) {
                outOpen = false;
              }
            } else {
              readInto(errPipe[0], output.err, output.errTruncated);
              if ((fds[index].revents & (POLLHUP | POLLERR)) != 0 && (fds[index].revents & POLLIN) == 0) {
                errOpen = false;
              }
            }
          }
        } else {
          ::usleep(kPollIntervalMs * 1000);
        }
        if (!exited) {
          int probe = 0;
          const pid_t waited = ::waitpid(pid, &probe, WNOHANG);
          if (waited == pid) {
            exited = true;
            status = probe;
            if (WIFEXITED(status)) {
              exitCode = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
              exitCode = 128 + WTERMSIG(status);
            }
          }
        }
        if (exited && !outOpen && !errOpen) {
          break;
        }
        if (cancelled && exited) {
          break;
        }
      }
      if (!exited) {
        int probe = 0;
        while (::waitpid(pid, &probe, 0) < 0 && errno == EINTR) {
        }
        status = probe;
        if (WIFEXITED(status)) {
          exitCode = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
          exitCode = 128 + WTERMSIG(status);
        }
      }
      if (outOpen) {
        ::close(outPipe[0]);
      }
      if (errOpen) {
        ::close(errPipe[0]);
      }
      if (handle) {
        handle->pid.store(0, std::memory_order_relaxed);
      }
      ExecutionResult result;
      result.exitCode = exitCode;
      result.stdoutText = std::move(output.out);
      result.stderrText = std::move(output.err);
      result.cancelled = handle && handle->cancelled.load(std::memory_order_relaxed);
      if (output.outTruncated) {
        result.stdoutText += "\n[output truncated]";
      }
      if (output.errTruncated) {
        result.stderrText += "\n[output truncated]";
      }
      // Script output is arbitrary bytes: make it valid UTF-8 so the panel and the JSON request
      // payload never carry invalid sequences.
      result.stdoutText = sanitizedUtf8(result.stdoutText);
      result.stderrText = sanitizedUtf8(result.stderrText);
      return result;
    }

    gboolean runPosted(gpointer data) {
      auto* task = static_cast<std::function<void()>*>(data);
      (*task)();
      return G_SOURCE_REMOVE;
    }

    void postToMain(std::function<void()> task) {
      auto* heap = new std::function<void()>(std::move(task));
      g_main_context_invoke_full(g_main_context_default(), G_PRIORITY_DEFAULT, &runPosted, heap, [](gpointer data) {
        delete static_cast<std::function<void()>*>(data);
      });
    }
  } // namespace

  void AiExecutionHandle::cancel() noexcept {
    cancelled.store(true, std::memory_order_relaxed);
    if (const int child = pid.load(std::memory_order_relaxed); child > 0) {
      (void)::kill(-child, SIGKILL);
      (void)::kill(child, SIGKILL);
    }
  }

  ExecutionResult AiExecutor::executeBlocking(
      const std::string& workingDirectory, const std::string& language, const std::string& script, bool userConfirmed,
      const std::shared_ptr<AiExecutionHandle>& handle, const AiSafetyConfig& safety
  ) {
    if (handle && handle->cancelled.load(std::memory_order_relaxed)) {
      ExecutionResult result = failure(i18n::tr("ai.error.cancelled"));
      result.cancelled = true;
      return result;
    }
    if (language != "bash" && language != "python") {
      return failure(i18n::tr("ai.safety.error.unsupported-language", "language", language));
    }
    AiScriptResult scriptResult;
    scriptResult.language = language;
    scriptResult.script = script;
    scriptResult.riskLevel = "low";
    const ScriptAssessment assessment = assessAiScript(scriptResult, workingDirectory, safety);
    if (!assessment.allowed()) {
      return failure(joinErrors(assessment.blockers));
    }
    if (assessment.level == ScriptRiskLevel::Risky && safety.requireConfirmation && !userConfirmed) {
      return failure(i18n::tr("ai.error.confirmation-required"));
    }
    std::error_code ec;
    const auto cwd = std::filesystem::absolute(std::filesystem::path(workingDirectory), ec);
    if (ec || !std::filesystem::is_directory(cwd, ec)) {
      return failure(i18n::tr("ai.error.invalid-working-dir", "path", workingDirectory));
    }

    const std::string tempTemplate = std::string("/tmp/luciole-ai-XXXXXX") + (language == "python" ? ".py" : ".sh");
    std::vector<char> templateBuffer(tempTemplate.begin(), tempTemplate.end());
    templateBuffer.push_back('\0');
    const int fd = ::mkstemps(templateBuffer.data(), 3);
    if (fd < 0) {
      return failure(i18n::tr("ai.error.temp-file", "detail", std::strerror(errno)));
    }
    TempScript temp{.path = std::string(templateBuffer.data())};
    if (::fchmod(fd, S_IRWXU) != 0 || !writeAll(fd, script)) {
      const std::string detail = std::strerror(errno);
      ::close(fd);
      return failure(i18n::tr("ai.error.temp-file", "detail", detail));
    }
    ::close(fd);

    std::vector<std::string> argv;
    bool sandboxed = false;
    if (safety.sandbox) {
      gchar* bwrapPath = g_find_program_in_path("bwrap");
      if (bwrapPath != nullptr) {
        static std::once_flag probeOnce;
        static bool probeOk = false;
        std::call_once(probeOnce, [path = std::string(bwrapPath)] {
          const ExecutionResult probe =
              runProcess({path, "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc", "true"}, "/", {});
          probeOk = probe.exitCode == 0;
        });
        if (probeOk) {
          argv = buildSandboxedCommand(cwd.string(), temp.path, language);
          argv[0] = bwrapPath;
          sandboxed = true;
        }
        g_free(bwrapPath);
      }
    }
    if (!sandboxed) {
      if (language == "bash") {
        argv = {"/bin/bash", temp.path};
      } else {
        argv = {"python3", temp.path};
      }
    }
    ExecutionResult result = runProcess(argv, cwd.string(), handle);
    if (safety.sandbox && !sandboxed) {
      const std::string note = i18n::tr("ai.sandbox.unavailable");
      if (!result.stderrText.empty()) {
        result.stderrText = note + "\n" + result.stderrText;
      } else {
        result.stderrText = note;
      }
    }
    if (result.cancelled) {
      const std::string cancelledMessage = i18n::tr("ai.error.cancelled");
      if (!result.stderrText.empty()) {
        result.stderrText += '\n';
      }
      result.stderrText += cancelledMessage;
    }
    return result;
  }

  std::vector<std::string> buildSandboxedCommand(
      const std::string& workingDirectory, const std::string& scriptPath, const std::string& language
  ) {
    std::vector<std::string> argv = {
        "bwrap", "--die-with-parent", "--ro-bind", "/",         "/",        "--dev",    "/dev", "--proc",
        "/proc", "--tmpfs",           "/tmp",      "--ro-bind", scriptPath, scriptPath,
    };
    const char* runtime = g_getenv("XDG_RUNTIME_DIR");
    if (runtime != nullptr && *runtime != '\0' && g_file_test(runtime, G_FILE_TEST_IS_DIR)) {
      argv.insert(argv.end(), {"--bind", runtime, runtime});
    }
    if (g_file_test("/tmp/.X11-unix", G_FILE_TEST_IS_DIR)) {
      argv.insert(argv.end(), {"--ro-bind", "/tmp/.X11-unix", "/tmp/.X11-unix"});
    }
    argv.insert(argv.end(), {"--bind", workingDirectory, workingDirectory, "--chdir", workingDirectory, "--"});
    if (language == "bash") {
      argv.emplace_back("/bin/bash");
    } else {
      argv.emplace_back("python3");
    }
    argv.push_back(scriptPath);
    return argv;
  }

  std::shared_ptr<AiExecutionHandle> AiExecutor::executeAsync(
      const std::string& workingDirectory, const std::string& language, const std::string& script, bool userConfirmed,
      std::function<void(ExecutionResult)> callback, const AiSafetyConfig& safety
  ) {
    auto handle = std::make_shared<AiExecutionHandle>();
    std::thread([handle, workingDirectory, language, script, userConfirmed, safety,
                 callback = std::move(callback)] mutable {
      auto result = executeBlocking(workingDirectory, language, script, userConfirmed, handle, safety);
      if (callback) {
        postToMain([callback = std::move(callback), result = std::move(result)] mutable {
          callback(std::move(result));
        });
      }
    }).detach();
    return handle;
  }

} // namespace luciole::ai
