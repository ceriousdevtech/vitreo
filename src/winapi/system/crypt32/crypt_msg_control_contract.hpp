// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/types.hpp>
#include <array>

namespace vitreo::winapi::inline crypt32 {

// Audited against wincrypt.h and Windows by crypt_msg_control_probe.c.
enum class MessageControl : u32 {
    VerifySignature = 1, Decrypt = 2, VerifyHash = 5,
    AddSigner = 6, DeleteSigner = 7, AddSignerUnauthenticatedAttribute = 8,
    DeleteSignerUnauthenticatedAttribute = 9, AddCertificate = 10,
    DeleteCertificate = 11, AddCrl = 12, DeleteCrl = 13,
    AddAttributeCertificate = 14, DeleteAttributeCertificate = 15,
    KeyTransportDecrypt = 16, KeyAgreementDecrypt = 17, MailListDecrypt = 18,
    VerifySignatureEx = 19, AddCmsSignerInfo = 20, EnableStrongSignature = 21
};
inline constexpr std::array<MessageControl, 19> kMessageControls{
    MessageControl::VerifySignature, MessageControl::Decrypt, MessageControl::VerifyHash,
    MessageControl::AddSigner, MessageControl::DeleteSigner,
    MessageControl::AddSignerUnauthenticatedAttribute,
    MessageControl::DeleteSignerUnauthenticatedAttribute, MessageControl::AddCertificate,
    MessageControl::DeleteCertificate, MessageControl::AddCrl, MessageControl::DeleteCrl,
    MessageControl::AddAttributeCertificate, MessageControl::DeleteAttributeCertificate,
    MessageControl::KeyTransportDecrypt, MessageControl::KeyAgreementDecrypt,
    MessageControl::MailListDecrypt, MessageControl::VerifySignatureEx,
    MessageControl::AddCmsSignerInfo, MessageControl::EnableStrongSignature
};
enum class MessageSignerType : u32 { PublicKey = 1, Certificate = 2, Chain = 3, Null = 4 };

struct MessageControlLayout {
    u32 size, provider, index, type, signer;
    explicit MessageControlLayout(bool is64)
        : size(is64 ? 32u : 20u), provider(is64 ? 8u : 4u),
          index(is64 ? 16u : 8u), type(index + 4), signer(type + 4) {}
    static constexpr u32 chain_count = 12;
    static constexpr u32 chain_array = 16;
    static constexpr u32 element_count = 12;
    static constexpr u32 element_array = 16;
};

inline constexpr u32 kMsgControlType = 0x8009100cu;
inline constexpr u32 kMsgInvalidType = 0x80091004u;
inline constexpr u32 kMsgSignerNotFound = 0x8009100eu;
inline constexpr u32 kMsgInvalidIndex = 0x80091008u;
inline constexpr u32 kMsgHashValue = 0x80091007u;
inline constexpr u32 kMsgUnknownAlgorithm = 0x80091002u;
inline constexpr u32 kMsgBadSignature = 0x80090006u;
inline constexpr u32 kMsgInvalidArgument = 0x80070057u;
inline constexpr u16 message_control_ordinal(bool is64) { return is64 ? 0x4ab : 0x4b8; }

} // namespace vitreo::winapi::crypt32
