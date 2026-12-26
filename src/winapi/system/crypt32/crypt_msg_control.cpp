// SPDX-License-Identifier: LGPL-2.1-only
// Contract: Microsoft Learn, wincrypt!CryptMsgControl and
// CMSG_CTRL_VERIFY_SIGNATURE_EX_PARA; crypt_msg_control_probe.c records the
// flags, error precedence, ignored fields and both guest layouts.
#include "crypt32.hpp"
#include "crypt32_internal.hpp"
#include "crypt_msg_control_contract.hpp"
#include "guest_block.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cstdio>

namespace vitreo::winapi::inline crypt32 {
namespace {

bool read_blob(Marshaler& m, GuestAddr blob, std::vector<u8>& out) {
    const auto size = m.read_u32(blob);
    const auto pointer = m.read_ptr(blob + (m.cpu_is_64bit() ? 8u : 4u));
    if (size.is_err() || pointer.is_err()) {
        crypt32::raise_access_violation(m, blob, false);
        return false;
    }
    if (size.value() > (16u << 20)) {
        crypt32::report_unimplemented("crypt32!CryptMsgControl", "certificate blob exceeds 16 MiB");
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return false;
    }
    out.resize(size.value());
    if (!out.empty() && m.memory().read_bytes(pointer.value(), out.data(), out.size()).is_err()) {
        crypt32::raise_access_violation(m, pointer.value(), false);
        return false;
    }
    return true;
}

void normalize_serial(std::vector<u8>& serial) {
    const auto first = std::find_if(serial.begin(), serial.end(), [](u8 b) { return b != 0; });
    serial.erase(serial.begin(), first);
}

} // namespace

u32 Crypt32Manager::crypt_msg_control(Marshaler& m) {
    using namespace crypt32;
    const u64 handle = m.arg(0);
    const auto control = static_cast<MessageControl>(m.arg32(2));
    const GuestAddr para = m.arg_ptr(3);
    const bool is64 = m.cpu_is_64bit();
    const u32 ps = is64 ? 8u : 4u;
    auto fail = [](u32 error) { set_last_error(error); return 0u; };

    QueryMessage message;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_query_messages.find(static_cast<u32>(handle));
        if (handle != static_cast<u32>(handle) || it == m_query_messages.end())
            return fail(error_codes::ERROR_INVALID_HANDLE);
        message = it->second;
    }
    if (control == MessageControl::VerifyHash) return fail(kMsgInvalidType);
    if (control != MessageControl::VerifySignature && control != MessageControl::VerifySignatureEx) {
        if (std::find(kMessageControls.begin(), kMessageControls.end(), control) == kMessageControls.end())
            return fail(kMsgControlType);
        char detail[96];
        std::snprintf(detail, sizeof detail, "control %u (message mutation, decryption or strong-signature policy)",
                      static_cast<u32>(control));
        report_unimplemented("crypt32!CryptMsgControl", detail);
        return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    }

    u32 index = 0;
    auto signer_type = MessageSignerType::PublicKey;
    GuestAddr key_info = 0;
    GuestAddr signer = 0;
    const CertLayout cert_layout(is64);
    if (control == MessageControl::VerifySignature) {
        std::vector<u8> issuer, serial;
        if (!read_blob(m, para + cert_layout.issuer, issuer) ||
            !read_blob(m, para + cert_layout.serial, serial)) return 0;
        std::reverse(serial.begin(), serial.end());
        normalize_serial(serial);
        auto found = std::find_if(message.signers.begin(), message.signers.end(),
            [&](const authenticode::SignerInfo& candidate) {
                auto candidate_serial = candidate.serial;
                normalize_serial(candidate_serial);
                return candidate.issuer == issuer && candidate_serial == serial;
            });
        if (found == message.signers.end()) return fail(kMsgSignerNotFound);
        index = static_cast<u32>(found - message.signers.begin());
        key_info = para + cert_layout.spki;
    } else {
        const MessageControlLayout layout(is64);
        const auto read_index = m.read_u32(para + layout.index);
        const auto read_type = m.read_u32(para + layout.type);
        const auto read_signer = m.read_ptr(para + layout.signer);
        if (read_index.is_err() || read_type.is_err() || read_signer.is_err()) {
            raise_access_violation(m, para, false);
            return 0;
        }
        index = read_index.value();
        if (index >= message.signers.size()) return fail(kMsgInvalidIndex);
        signer_type = static_cast<MessageSignerType>(read_type.value());
        signer = read_signer.value();
    }

    const auto& info = message.signers[index];
    const u32 content_error = verify_cmsg_content(info, message.content_value);
    if (content_error != 0) return fail(content_error);

    auto read_pointer = [&](GuestAddr at, GuestAddr& value) {
        const auto pointer = m.read_ptr(at);
        if (pointer.is_err()) { raise_access_violation(m, at, false); return false; }
        value = pointer.value();
        return true;
    };
    if (control == MessageControl::VerifySignatureEx) {
        switch (signer_type) {
        case MessageSignerType::PublicKey: key_info = signer; break;
        case MessageSignerType::Certificate:
            if (!read_pointer(signer + 3 * ps, key_info)) return 0;
            key_info += cert_layout.spki;
            break;
        case MessageSignerType::Chain: {
            GuestAddr array = 0, simple = 0, elements = 0, element = 0, context = 0;
            const auto count = m.read_u32(signer + MessageControlLayout::chain_count);
            if (count.is_err()) { raise_access_violation(m, signer, false); return 0; }
            if (count.value() == 0) return fail(kMsgInvalidArgument);
            if (!read_pointer(signer + MessageControlLayout::chain_array, array) ||
                !read_pointer(array, simple)) return 0;
            const auto element_count = m.read_u32(simple + MessageControlLayout::element_count);
            if (element_count.is_err()) { raise_access_violation(m, simple, false); return 0; }
            if (element_count.value() == 0) return fail(kMsgInvalidArgument);
            if (!read_pointer(simple + MessageControlLayout::element_array, elements) ||
                !read_pointer(elements, element) || !read_pointer(element + ps, context) ||
                !read_pointer(context + 3 * ps, key_info)) return 0;
            key_info += cert_layout.spki;
            break;
        }
        case MessageSignerType::Null: break;
        default: return fail(kMsgInvalidArgument);
        }
    }
    x509::PublicKeyInfo key;
    const x509::PublicKeyInfo* public_key = nullptr;
    if (signer_type != MessageSignerType::Null) {
        if (!read_message_public_key_info(m, key_info, key)) {
            raise_access_violation(m, key_info, false);
            return 0;
        }
        public_key = &key;
    }
    const u32 error = verify_cmsg_signature(info, public_key, message.content_value);
    if (error != 0) return fail(error);
    set_last_error(error_codes::ERROR_SUCCESS);
    return 1;
}

} // namespace vitreo::winapi::crypt32
