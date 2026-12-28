#pragma once

#include "publication_archive.hpp"

namespace ghn::publication {

struct ArchiveBatch {
    std::vector<Ticket> entries;
    Seal seal;
    bool pending = false;
    double confirmed = 0;
};

struct ArchiveTurn {
    long long first = 0, boundary = 0;
};

class Catalog {
public:
    explicit Catalog(State& state) : state_(state) {}
    long long reusable() const;
    void install();
    bool installed() const;
    json::Value status() const;
    json::Value receipts(const std::string& destination, long long after) const;
    ArchiveBatch next(const ArchivePolicy&, const Manifest& grant, long long after) const;
    ArchiveBatch batch(const std::string& sha) const;
    void reserve(const Seal&, const std::vector<Ticket>&);
    void confirm(const Seal&);
    ArchiveTurn due(const Manifest&, bool retiring, const ArchivePolicy&);
    void issue(const Manifest&, bool retiring, long long sequence, const std::string& reason, long long boundary = 0);
    json::Value audit() const;
    ArchiveBatch retirement_batch(const std::string& approval, long long after) const;
    std::string retirement(const Ticket&) const;
    bool retired_receipt(const std::string& delivery, const json::Value& key) const;
    bool busy(const std::string& source) const;
    void mark(const Ticket&, const std::string& identity, bool complete);

private:
    long long ready(const Manifest&, bool retiring, long long after, const ArchivePolicy&, long long& held) const;
    State& state_;
};

json::Value inspection(const Policy&, State&);
json::Value manage(const Policy&, State&, const std::string& action, const json::Value& request);
json::Value retire_pass(const Policy&, const std::string& destination, long long after, const std::string& review,
                        const std::string& automatic_grant = {}, std::stop_token stop = {});
json::Value archive_pass(const Policy&, const std::string& destination, long long after, const std::string& review,
                         const std::string& automatic_grant = {}, std::stop_token stop = {});
}  // namespace ghn::publication
