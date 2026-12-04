#pragma once

#include <string>

namespace blitzdj
{
    bool extractTarBz2(
        const std::string& archive,
        const std::string& destination,
        std::string& error
    );
}
