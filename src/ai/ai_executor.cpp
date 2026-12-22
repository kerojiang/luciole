#include "ai/ai_executor.h"

#include "ai/ai_safety_checker.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <glib.h>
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

    const char* kDryRunPrelude = R"LUCIOLE(
# Luciole AI dry-run: mutating commands only report what they would do.
__luciole_dry() { printf 'Would %s\n' "$*"; }
mv() { __luciole_dry "move:" "$@"; }
cp() { __luciole_dry "copy:" "$@"; }
mkdir() { __luciole_dry "create directory:" "$@"; }
rmdir() { __luciole_dry "remove directory:" "$@"; }
rm() { __luciole_dry "remove:" "$@"; }
touch() { __luciole_dry "touch:" "$@"; }
chmod() { __luciole_dry "change permissions:" "$@"; }
chown() { __luciole_dry "change owner:" "$@"; }
chgrp() { __luciole_dry "change group:" "$@"; }
ln() { __luciole_dry "link:" "$@"; }
install() { __luciole_dry "install:" "$@"; }
truncate() { __luciole_dry "truncate:" "$@"; }
dd() { __luciole_dry "dd:" "$@"; }
rsync() { __luciole_dry "rsync:" "$@"; }
tee() { __luciole_dry "write:" "$@"; cat > /dev/null; }
sed() {
  for __luciole_a in "$@"; do
    case "$__luciole_a" in -i|-i*|--in-place*) __luciole_dry "edit in place:" "$@"; return 0;; esac
  done
  command sed "$@"
}
find() {
  for __luciole_a in "$@"; do
    case "$__luciole_a" in -delete|-exec|-execdir|-ok|-okdir) __luciole_dry "find action:" "$@"; return 0;; esac
  done
  command find "$@"
}
)LUCIOLE";

    const char* kPythonDryRunRunner = R"PYTHON(
import builtins, io, os, runpy, shutil, sys

def _luciole_would(message):
    print("Would " + message)

_luciole_real_open = builtins.open

def _luciole_dry_open(file, mode="r", *args, **kwargs):
    if isinstance(mode, str) and any(ch in mode for ch in "wax+"):
        _luciole_would("write: %s" % (file,))
        return io.BytesIO() if "b" in mode else io.StringIO()
    return _luciole_real_open(file, mode, *args, **kwargs)

builtins.open = _luciole_dry_open
io.open = _luciole_dry_open

def _luciole_wrap(module, name, verb):
    real = getattr(module, name)
    def wrapper(*args, **kwargs):
        _luciole_would("%s: %s" % (verb, " ".join(str(a) for a in args)))
        return None
    setattr(module, name, wrapper)

for _name, _verb in (
    ("mkdir", "create directory"), ("makedirs", "create directory"),
    ("remove", "remove"), ("unlink", "remove"), ("rmdir", "remove directory"),
    ("removedirs", "remove directory"), ("rename", "rename"), ("replace", "rename"),
    ("chmod", "change permissions"), ("chown", "change owner"),
    ("symlink", "link"), ("link", "link"), ("truncate", "truncate"),
):
    _luciole_wrap(os, _name, _verb)
for _name, _verb in (
    ("copy", "copy"), ("copy2", "copy"), ("copyfile", "copy"),
    ("move", "move"), ("rmtree", "remove"), ("copytree", "copy"),
):
    _luciole_wrap(shutil, _name, _verb)

_script = sys.argv[1]
sys.argv = [_script]
runpy.run_path(_script, run_name="__main__")
)PYTHON";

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

    // Replaces output redirections with /dev/null so a dry run cannot create or truncate files.
    std::string neutralizeBashWrites(const std::string& script) {
      std::string out;
      out.reserve(script.size() + 32);
      std::size_t i = 0;
      bool single = false;
      bool dbl = false;
      bool escaped = false;
      while (i < script.size()) {
        const char c = script[i];
        if (escaped) {
          out.push_back(c);
          escaped = false;
          ++i;
          continue;
        }
        if (c == '\\' && !single) {
          out.push_back(c);
          escaped = true;
          ++i;
          continue;
        }
        if (c == '\'' && !dbl) {
          single = !single;
          out.push_back(c);
          ++i;
          continue;
        }
        if (c == '"' && !single) {
          dbl = !dbl;
          out.push_back(c);
          ++i;
          continue;
        }
        if (!single && !dbl && c == '>') {
          if (i + 1 < script.size() && script[i + 1] == '&') {
            out += ">&";
            i += 2;
            continue;
          }
          ++i;
          if (i < script.size() && (script[i] == '>' || script[i] == '|')) {
            ++i;
          }
          while (i < script.size() && (script[i] == ' ' || script[i] == '\t')) {
            out.push_back(script[i]);
            ++i;
          }
          if (i < script.size()
              && script[i] != ';'
              && script[i] != '&'
              && script[i] != '|'
              && script[i] != ')'
              && script[i] != '\n') {
            if (script[i] == '\'' || script[i] == '"') {
              const char quote = script[i++];
              while (i < script.size()) {
                if (script[i] == '\\' && quote == '"' && i + 1 < script.size()) {
                  i += 2;
                  continue;
                }
                if (script[i] == quote) {
                  ++i;
                  break;
                }
                ++i;
              }
            } else {
              while (i < script.size()
                     && !std::isspace(static_cast<unsigned char>(script[i]))
                     && script[i] != ';'
                     && script[i] != '&'
                     && script[i] != '|'
                     && script[i] != ')') {
                ++i;
              }
            }
          }
          out += "> /dev/null";
          continue;
        }
        out.push_back(c);
        ++i;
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
        const std::vector<std::string>& argv, const std::string& cwd, int timeoutSeconds,
        const std::shared_ptr<AiExecutionHandle>& handle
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
      bool timedOut = false;
      int status = 0;
      int exitCode = -1;
      const auto timeout = std::chrono::seconds(std::clamp(timeoutSeconds, 1, 3600));
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      const auto killGroup = [&] {
        (void)::kill(-pid, SIGKILL);
        (void)::kill(pid, SIGKILL);
      };
      while (true) {
        const bool cancelled = handle && handle->cancelled.load(std::memory_order_relaxed);
        if (cancelled || timedOut) {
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
        if (!exited && !cancelled && !timedOut && std::chrono::steady_clock::now() >= deadline) {
          timedOut = true;
          killGroup();
        }
        if ((cancelled || timedOut) && exited) {
          break;
        }
        if (cancelled && !exited) {
          // wait until the killed child is reaped below
          continue;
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
      result.timedOut = timedOut;
      result.cancelled = handle && handle->cancelled.load(std::memory_order_relaxed);
      if (output.outTruncated) {
        result.stdoutText += "\n[output truncated]";
      }
      if (output.errTruncated) {
        result.stderrText += "\n[output truncated]";
      }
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

  std::string AiExecutor::bashDryRunScript(const std::string& script) {
    std::string out;
    out.reserve(script.size() + 2048);
    out += kDryRunPrelude;
    out += '\n';
    out += neutralizeBashWrites(script);
    return out;
  }

  ExecutionResult AiExecutor::executeBlocking(
      const AiConfig& config, const std::string& workingDirectory, const std::string& language,
      const std::string& script, bool dryRun, bool userConfirmed, const std::shared_ptr<AiExecutionHandle>& handle
  ) {
    if (!userConfirmed) {
      return failure(i18n::tr("ai.error.confirmation-required"));
    }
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
    const SafetyResult safety = checkAiScript(scriptResult, config, workingDirectory);
    if (!safety.allowed) {
      return failure(joinErrors(safety.errors));
    }
    std::error_code ec;
    const auto cwd = std::filesystem::absolute(std::filesystem::path(workingDirectory), ec);
    if (ec || !std::filesystem::is_directory(cwd, ec)) {
      return failure(i18n::tr("ai.error.invalid-working-dir", "path", workingDirectory));
    }

    const std::string tempTemplate = std::string("/tmp/luciole-ai-XXXXXX") + (language == "python" ? ".py" : ".sh");
    std::vector<char> templateBuffer(tempTemplate.begin(), tempTemplate.end());
    templateBuffer.push_back('\0');
    const int fd = ::mkstemps(templateBuffer.data(), language == "python" ? 3 : 3);
    if (fd < 0) {
      return failure(i18n::tr("ai.error.temp-file", "detail", std::strerror(errno)));
    }
    TempScript temp{.path = std::string(templateBuffer.data())};
    if (::fchmod(fd, S_IRWXU) != 0
        || !writeAll(fd, language == "bash" ? (dryRun ? bashDryRunScript(script) : script) : script)) {
      const std::string detail = std::strerror(errno);
      ::close(fd);
      return failure(i18n::tr("ai.error.temp-file", "detail", detail));
    }
    ::close(fd);

    std::vector<std::string> argv;
    if (language == "bash") {
      argv = {"/bin/bash", temp.path};
    } else if (dryRun) {
      argv = {"python3", "-c", kPythonDryRunRunner, temp.path};
    } else {
      argv = {"python3", temp.path};
    }
    ExecutionResult result = runProcess(argv, cwd.string(), config.timeoutSeconds, handle);
    if (result.timedOut) {
      const std::string timeoutMessage = i18n::tr("ai.error.exec-timeout", "seconds", config.timeoutSeconds);
      if (!result.stderrText.empty()) {
        result.stderrText += '\n';
      }
      result.stderrText += timeoutMessage;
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

  std::shared_ptr<AiExecutionHandle> AiExecutor::executeAsync(
      const AiConfig& config, const std::string& workingDirectory, const std::string& language,
      const std::string& script, bool dryRun, bool userConfirmed, std::function<void(ExecutionResult)> callback
  ) {
    auto handle = std::make_shared<AiExecutionHandle>();
    std::thread([handle, config, workingDirectory, language, script, dryRun, userConfirmed,
                 callback = std::move(callback)] mutable {
      auto result = executeBlocking(config, workingDirectory, language, script, dryRun, userConfirmed, handle);
      if (callback) {
        postToMain([callback = std::move(callback), result = std::move(result)] mutable {
          callback(std::move(result));
        });
      }
    }).detach();
    return handle;
  }

} // namespace luciole::ai
