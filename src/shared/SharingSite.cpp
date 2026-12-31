#include "SharingSite.hpp"

#include <algorithm>
#include <string_view>

static int hexDigit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Hosts reach us in ASCII, with other scripts as "xn--", so that a look-alike shows as one.
static bool hostCharacter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || std::string_view{".-_:[]"}.contains(c);
}

std::string sharingSite(const std::string& requestHandle) {
    // .../request/<sender>/enzim_site_<host in hex>_<random>
    static constexpr std::string_view PATH = "/org/freedesktop/portal/desktop/request/", MARK = "/enzim_site_";
    static constexpr size_t           LONGEST_HOST = 253;

    std::string_view                  rest = requestHandle;
    if (!rest.starts_with(PATH))
        return "";
    rest.remove_prefix(PATH.size());
    rest.remove_prefix(std::min(rest.find('/'), rest.size()));
    if (!rest.starts_with(MARK))
        return "";
    rest.remove_prefix(MARK.size());
    const auto HEX = rest.substr(0, rest.find('_'));
    if (HEX.size() == rest.size() || HEX.empty() || HEX.size() % 2 || HEX.size() > 2 * LONGEST_HOST)
        return "";

    std::string site;
    for (size_t i = 0; i < HEX.size(); i += 2) {
        const int HIGH = hexDigit(HEX[i]), LOW = hexDigit(HEX[i + 1]);
        if (HIGH < 0 || LOW < 0 || !hostCharacter(HIGH << 4 | LOW))
            return "";
        site += HIGH << 4 | LOW;
    }
    return site;
}
