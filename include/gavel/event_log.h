#pragma once
// Durable, replicated event log for coordinators, backed by a Kestrel cluster (one topic,
// one partition, acks=all). Every state change of the judge service (a submission, a verdict, a
// leadership claim, a heartbeat) is an event in this log, and a coordinator's state is a
// deterministic replay of it. Readers only see committed events (below Kestrel's high
// watermark), so every coordinator replays exactly the same history.

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace kestrel {
class ClusterClient;
}

namespace gavel {

struct LogEvent {
    uint64_t offset = 0;
    std::string data;
};

class EventLog {
public:
    virtual ~EventLog() = default;
    // Appends one event once it is replicated (acks=all) and returns its offset. Throws on failure.
    virtual uint64_t append(const std::string& data) = 0;
    // Committed events starting at `from` (may be empty).
    virtual std::vector<LogEvent> read(uint64_t from) = 0;
};

class KestrelEventLog : public EventLog {
public:
    KestrelEventLog(std::vector<std::pair<std::string, uint16_t>> brokers, std::string topic);
    ~KestrelEventLog() override;
    uint64_t append(const std::string& data) override;
    std::vector<LogEvent> read(uint64_t from) override;

private:
    std::vector<std::pair<std::string, uint16_t>> brokers_;
    std::string topic_;
    std::unique_ptr<kestrel::ClusterClient> writer_;
    std::unique_ptr<kestrel::ClusterClient> reader_;
    std::mutex writeMu_, readMu_;  // ClusterClient is not thread-safe
};

}  // namespace gavel
