// The sealed output of a research run: a private directory with the whole result, what it was asked with
// (reservation.json) and a receipt (receipt.json) that is written last, so an archive without one is not whole.
// Files and digests are the Python version's. The seal says the bytes are the run's, not that they are true.
#pragma once
#include <string>

#include "json.hpp"
#include "private_store.hpp"

namespace ghn::research {

using json::Value;

struct Recipe;

// A plain file no larger than allowed, never through a link at its end.
std::string bounded_file(const std::string& path, long long most_bytes);

struct Sealed {
    Value receipt, result;
};

class ResultArchive {
public:
    // Makes the directory, which must not exist. Without a reservation the run cannot be gone on with.
    static ResultArchive create(const std::string& path, const std::string& run_id);
    static ResultArchive reserve(const std::string& path, const Value& reservation, long long most_bytes);
    // The same output, still unfinished.
    static ResultArchive resume(const std::string& path, const Value& reservation, long long most_bytes);
    // Returns the receipt, a chimera.research-archive/1.
    Value write(const Value& result, long long most_bytes);

private:
    ResultArchive(std::string path, std::string run_id);
    void lock();
    std::string path_, run_id_;
    Descriptor directory_;
};

// ghimera.command-output/1: which question and recipe the output is for.
Value reservation_of(const std::string& run_id, const Recipe& recipe, const Value& request);
Sealed read_archive(const std::string& path, long long most_bytes);
// A finished output, exactly as it was sealed, for exactly this reservation.
Sealed finished_output(const std::string& path, const Value& reservation, long long most_bytes, long long most_reservation_bytes);

}  // namespace ghn::research
