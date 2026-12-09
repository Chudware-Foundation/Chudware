#pragma once

#include <cstddef>

namespace chudware::security::mldsa65 {

inline constexpr std::size_t kPublicKeyBytes = 1952;
inline constexpr std::size_t kSignatureBytes = 3309;

// FIPS 204 ML-DSA-65 signature verification (ML-DSA.Verify, pure variant, with
// an empty context string). Verify-only: the host never signs, and every input
// here is public, so the implementation favours clarity over constant time.
// Returns true only for a well-formed signature that verifies.
bool verify(const unsigned char* publicKey, std::size_t publicKeyLength,
            const unsigned char* message, std::size_t messageLength,
            const unsigned char* signature, std::size_t signatureLength);

}  // namespace chudware::security::mldsa65
