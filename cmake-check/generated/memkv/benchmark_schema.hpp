#pragma once

#include <string_view>

namespace memkv {

inline constexpr std::string_view benchmark_result_schema = R"memkv_schema({
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "title": "MemKV benchmark result",
  "type": "object",
  "required": ["benchmark", "git_commit", "build_type", "environment", "config", "results"],
  "properties": {
    "benchmark": {"type": "string", "minLength": 1},
    "git_commit": {"type": ["string", "null"]},
    "build_type": {"type": "string"},
    "environment": {"type": "object"},
    "config": {"type": "object"},
    "results": {
      "type": "object",
      "required": [
        "throughput_ops_sec",
        "latency_p50_us",
        "latency_p95_us",
        "latency_p99_us",
        "latency_p999_us",
        "memory_bytes",
        "errors"
      ],
      "properties": {
        "throughput_ops_sec": {"type": ["number", "null"], "minimum": 0},
        "latency_p50_us": {"type": ["number", "null"], "minimum": 0},
        "latency_p95_us": {"type": ["number", "null"], "minimum": 0},
        "latency_p99_us": {"type": ["number", "null"], "minimum": 0},
        "latency_p999_us": {"type": ["number", "null"], "minimum": 0},
        "memory_bytes": {"type": ["integer", "null"], "minimum": 0},
        "errors": {"type": "integer", "minimum": 0}
      }
    }
  }
}

)memkv_schema";

}  // namespace memkv

