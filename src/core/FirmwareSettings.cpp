#include "alfs/core/FirmwareSettings.hpp"

#include <algorithm>
#include <cctype>

namespace alfs::core
{
std::string FirmwareSettings::effective_revision() const
{
    return revision.empty() ? std::string(kFallbackFirmwareRevision) : revision;
}

std::string FirmwareSettings::effective_intel_microcode_revision() const
{
    return intel_microcode_revision.empty() ? std::string(kFallbackIntelMicrocodeRevision)
                                            : intel_microcode_revision;
}

bool is_valid_firmware_revision(std::string_view revision)
{
    if (revision.empty() || revision.size() > 100 || revision.front() == '.' ||
        revision.front() == '-')
        return false;
    return std::ranges::all_of(revision,
                               [](unsigned char ch)
                               { return std::isalnum(ch) != 0 || ch == '.' || ch == '_' || ch == '-'; });
}

bool is_sha256_hex(std::string_view digest)
{
    return digest.size() == 64 &&
           std::ranges::all_of(digest, [](unsigned char ch) { return std::isxdigit(ch) != 0; });
}
} // namespace alfs::core
