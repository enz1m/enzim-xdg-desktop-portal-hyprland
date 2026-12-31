#include "../src/shared/SharingSite.hpp"

#include <cstdio>

int main() {
    const std::string REQUEST  = "/org/freedesktop/portal/desktop/request/1_42/";
    int               failures = 0;
    const auto        check    = [&](const std::string& token, const std::string& site) {
        if (const auto GOT = sharingSite(REQUEST + token); GOT != site) {
            std::fprintf(stderr, "%s: \"%s\" instead of \"%s\"\n", token.c_str(), GOT.c_str(), site.c_str());
            ++failures;
        }
    };
    check("enzim_site_6d6565742e6578616d706c65_7", "meet.example");
    check("enzim_site_6d6565742e6578616d706c65_7/t1", "meet.example");
    check("WebKit6d65", "");
    check("t/enzim_site_6d_7", "");
    check("enzim_site__7", "");
    check("enzim_site_6d", "");
    check("enzim_site_6d6_7", "");
    // A space, a line break and a letter outside ASCII are no part of a host.
    check("enzim_site_6d20_7", "");
    check("enzim_site_6d0a_7", "");
    check("enzim_site_d0b0_7", "");
    return failures != 0;
}
