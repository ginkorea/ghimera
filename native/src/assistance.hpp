// Asking a person to deal with a login, a paywall or a human check in their own browser, and waiting.
// The collector shows what stopped it and where, and takes "resume" or "decline" for exactly that
// request. It asks for no password or code, and never acts on such a page itself.
#pragma once
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

class Assistant {
public:
    virtual ~Assistant() = default;
    virtual void ask(const json::Value& request) = 0;  // a ghimera.browser-assistance/1 record; one at a time
    // "resume" or "decline" once the person has answered this request; throws when no answer can come.
    virtual std::optional<std::string> answer() = 0;
    virtual void ended(bool answered) { (void)answered; }
    // Whether a person who came too late for their request has since dealt with this host. Asked once.
    virtual bool cleared(const std::string& host) { (void)host; return false; }
};

// [human_assistance]: at the terminal the collector was started from (ghimera.terminal-assistance/1), or
// through a private directory (ghimera.assistance-directory/1), for a collector without a terminal.
std::unique_ptr<Assistant> open_assistant(const json::Value& table);
std::unique_ptr<Assistant> terminal_assistant(const json::Value& table, int input, int output);

// ghimera-native assistance --dir DIR [--resume REQUEST | --decline REQUEST]
int assistance_command(const std::vector<std::string>& arguments, std::ostream& out, std::ostream& err);

}  // namespace ghn
