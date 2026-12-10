#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ledger::storage {

// CRC-32C (Castagnoli, reflected polynomial 0x82F63B78), the checksum used by
// iSCSI, ext4 metadata and many databases. Detects every burst error of up to
// 32 bits; a random corruption slips through with probability 2^-32.
// Table-driven software implementation, which is fast enough at this project's scale.
std::uint32_t crc32c(std::span<const std::byte> data);

}  // namespace ledger::storage
