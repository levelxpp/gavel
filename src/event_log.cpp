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

// Kestrel creates topics on the current leader only. If that leader is replaced before the
// topic reached the others, the new leader does not know it: create it again and retry.
uint64_t KestrelEventLog::append(const std::string& data) {
    std::lock_guard lock(writeMu_);
    kestrel::Record r;
    r.value.assign(data.begin(), data.end());
    for (int attempt = 0;; ++attempt) {
        try {
            return writer_->produce(topic_, 0, {r}, kestrel::kAcksAll).baseOffset;
        } catch (const kestrel::KafkaError& e) {
            if (e.code() != kestrel::ErrorCode::UnknownTopic || attempt >= 3) throw;
            writer_->createTopic(topic_, 1);
        }
    }
}

std::vector<LogEvent> KestrelEventLog::read(uint64_t from) {
    std::lock_guard lock(readMu_);
    std::vector<LogEvent> out;
    kestrel::FetchResult f;
    try {
        f = reader_->fetch(topic_, 0, from, 1 << 20);
    } catch (const kestrel::KafkaError& e) {
        if (e.code() != kestrel::ErrorCode::UnknownTopic) throw;
        return out;  // the next append re-creates it
    }
    for (const auto& r : f.records) out.push_back({r.offset, std::string(r.value.begin(), r.value.end())});
    return out;
}

}  // namespace gavel
