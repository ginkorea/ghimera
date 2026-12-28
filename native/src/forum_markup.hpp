#pragma once

#include <functional>
#include <libxml/tree.h>
#include <string>
#include <vector>

namespace ghn::forum_markup {

using Quote = std::function<bool(xmlNode*, const std::string&, const std::string&)>;
std::vector<std::string> post_links(xmlNode* content, const std::string& base, const Quote& quote = {});
bool has_class(xmlNode* n, const std::string& cls);
xmlNode* first_descendant(xmlNode* n, const std::function<bool(xmlNode*)>& pred);
void collect(xmlNode* n, const std::function<bool(xmlNode*)>& pred, std::vector<xmlNode*>& out);

}  // namespace ghn::forum_markup
