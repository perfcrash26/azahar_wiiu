// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <cstdlib>
#include <string>
#include "common/common_types.h"

namespace Common {

/// Feature switches (Wii U battery.cfg runs or settings.txt) as one read-only interface: each
/// subsystem applies its own keys (ApplyKeys) from it; the frontend supplies the source.
class FeatureKeys {
public:
    virtual ~FeatureKeys() = default;

    /// The raw value, or `def` when the key is not set
    virtual std::string Get(const char* key, const char* def = "") const = 0;

    /// On unless "0", "false", "no" or empty
    bool On(const char* key, bool def) const {
        const std::string value = Get(key, def ? "1" : "0");
        return value != "0" && value != "false" && value != "no" && !value.empty();
    }

    /// A number (decimal, 0x hex or 0 octal), or `def` when the key is not set
    u32 Num(const char* key, u32 def) const {
        const std::string value = Get(key);
        return value.empty() ? def : static_cast<u32>(std::strtoul(value.c_str(), nullptr, 0));
    }

    bool Has(const char* key) const {
        return !Get(key).empty();
    }
};

} // namespace Common
