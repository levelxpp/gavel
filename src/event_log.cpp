#include "gavel/event_log.h"

#include "kestrel/client.h"

namespace gavel {

KestrelEventLog::KestrelEventLog(std::vector<std::pair<std::string, uint16_t>> brokers, std::string topic)
    : brokers_(std::move(brokers)), topic_(std::move(topic)) {
    writer_ = std::make_unique<kestrel::ClusterClient>(brokers_, 3000, 10000);
    reader_ = std::make_unique<kestrel::ClusterClient>(brokers_, 3000, 10000);
    writer_->createTopic(topic_, 1);  // ignores "already exists"
}

KestrelEventLog::~KestrelEventLog() = default;

uint64_t KestrelEventLog::append(const std::string& data) {
    std::lock_guard lock(writeMu_);
    kestrel::Record r;
    r.value.assign(data.begin(), data.end());
    return writer_->produce(topic_, 0, {r}, kestrel::kAcksAll).baseOffset;
}

std::vector<LogEvent> KestrelEventLog::read(uint64_t from) {
    std::lock_guard lock(readMu_);
    std::vector<LogEvent> out;
    const auto f = reader_->fetch(topic_, 0, from, 1 << 20);
    for (const auto& r : f.records) out.push_back({r.offset, std::string(r.value.begin(), r.value.end())});
    return out;
}

}  // namespace gavel
