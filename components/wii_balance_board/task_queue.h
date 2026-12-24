#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <tuple>
#include <vector>

namespace esphome::wii_balance_board::detail {

// Simple timer queue. Tasks are kept in a min-heap, so front() is always the task that is due first.
// (The original used a max-heap, which made front() the task with the LATEST deadline.)
class TaskQueue {
  using Task = std::tuple<uint64_t, int, std::function<void(int)>>;
  std::vector<Task> tasks;

  static bool later(const Task &a, const Task &b) { return std::get<0>(a) > std::get<0>(b); }

 public:
  // Adds a task. A task with the same id is replaced, so an id never runs twice.
  void add(int taskId, uint64_t when, std::function<void(int)> callable) {
    cancel(taskId);
    tasks.emplace_back(when, taskId, std::move(callable));
    std::push_heap(tasks.begin(), tasks.end(), later);
  }

  void process(uint64_t now) {
    while (!tasks.empty() && std::get<0>(tasks.front()) <= now) {
      std::pop_heap(tasks.begin(), tasks.end(), later);
      // Move the task out first: the callback may add, cancel or reschedule tasks.
      Task task = std::move(tasks.back());
      tasks.pop_back();
      std::get<2>(task)(std::get<1>(task));
    }
  }

  bool reschedule(int taskId, uint64_t timestamp) {
    auto itr =
        std::find_if(tasks.begin(), tasks.end(), [taskId](const Task &task) { return std::get<1>(task) == taskId; });
    if (itr == tasks.end()) {
      return false;
    }
    std::get<0>(*itr) = timestamp;
    std::make_heap(tasks.begin(), tasks.end(), later);
    return true;
  }

  void cancel(int taskId) {
    auto itr = std::remove_if(tasks.begin(), tasks.end(),
                              [taskId](const Task &t) { return std::get<1>(t) == taskId; });
    if (itr != tasks.end()) {
      tasks.erase(itr, tasks.end());
      std::make_heap(tasks.begin(), tasks.end(), later);
    }
  }
};

}  // namespace esphome::wii_balance_board::detail
