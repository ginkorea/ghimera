// A kept page as the Python core's Document record, and back.
#pragma once
#include "evidence.hpp"

namespace ghn::ai {

json::Value document_record(const KeptPage& page);
json::Value extracted_record(const KeptPage& page);  // its part about the text
void take_about(KeptPage& page);  // the pages of a scan and the words of pictures, from what `about` holds of them
KeptPage page_of(const json::Value& document);       // throws when the bytes are not those of the digest

}  // namespace ghn::ai
