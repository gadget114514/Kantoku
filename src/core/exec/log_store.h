#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace kantoku::exec {

using Path = std::filesystem::path;

class ExecutionLogStore {
 public:
  explicit ExecutionLogStore(Path data_dir);

  Path save(std::string_view stream_name, std::string_view raw,
            const std::vector<std::string>& known_secrets = {});

  const Path& data_dir() const { return data_dir_; }
  Path logs_dir() const { return data_dir_ / "logs"; }

 private:
  Path data_dir_;
  std::atomic<unsigned long long> counter_{0};
};

}  // namespace kantoku::exec
