#pragma once
// A HOST WITH FALLBACKS: "login.florem.net,192.168.0.22" = try the name, and if it does not resolve or
// does not answer, the next one. A single name or address (what every caller passed until now) is a
// list of one, so nothing that already works changes.
//
// Why a list in the same string and not a second setting: the address travels through every layer as
// one string (env, menu field, the zone address the head hands out, `socialHost` in the login answer),
// and each of those already has room for it. One string means the fallback reaches every hop without
// a new field anywhere.
#include <string>
#include <vector>

namespace DGS
{
    /// The candidates of a host spec, in order, without spaces; empty entries are skipped.
    inline std::vector<std::string> hostCandidates(const std::string& spec)
    {
        std::vector<std::string> out;
        size_t start = 0;
        while (start <= spec.size())
        {
            size_t end = spec.find(',', start);
            if (end == std::string::npos) end = spec.size();
            size_t a = start, b = end;
            while (a < b && (spec[a] == ' ' || spec[a] == '\t')) ++a;
            while (b > a && (spec[b - 1] == ' ' || spec[b - 1] == '\t')) --b;
            if (b > a) out.push_back(spec.substr(a, b - a));
            start = end + 1;
        }
        return out;
    }

    /// The public name of something under an optional domain: `publicName("zone-2", "florem.net")` =
    /// "zone-2.florem.net,<fallback>". No domain → just the fallback, as before DNS existed.
    inline std::string publicName(const std::string& label, const std::string& domain, const std::string& fallback)
    {
        if (domain.empty()) return fallback;
        const std::string name = label + "." + domain;
        return fallback.empty() ? name : name + "," + fallback;
    }
}
