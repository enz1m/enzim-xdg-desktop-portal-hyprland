#pragma once

#include <string>

// The host of the page that asks for the screen, as the browser engine writes it into the token of
// its portal request, or empty. Only a request of a verified browser may be read this way.
std::string sharingSite(const std::string& requestHandle);
