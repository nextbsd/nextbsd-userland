// apply.hpp — what setting a time zone actually does.
//
// Separated from the UI so the non-interactive path (`tzsetup Europe/London`)
// and the tests exercise exactly the code the dialog runs. Every path is a
// parameter rather than a constant for the same reason: the tests point the
// whole lot at a staged directory and assert the files, without touching /etc
// and without privilege.
#pragma once
#include <string>

namespace tz {

struct Paths {
  std::string zoneinfo   = "/usr/share/zoneinfo";
  std::string localtime  = "/etc/localtime";
  std::string db         = "/var/db/zoneinfo";
};

// The zone recorded in /var/db/zoneinfo, or "" when none is.
std::string current_zone(const Paths& p);

// Copy zoneinfo/<zone> over localtime and record the name in db.
// Returns "" on success, else a message naming what failed.
std::string set_zone(const Paths& p, const std::string& zone);

}  // namespace tz
