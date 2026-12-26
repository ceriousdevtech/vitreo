/// @file nt_object_types.cpp
/// @brief HandleType -> NT object type name and its recorded constants.

#include "winapi/system/ntdll/nt_object_types.hpp"

#include <utility>

namespace vitreo::winapi::inline ntdll {

std::u16string_view nt_object_type_name(HandleType value) noexcept {
    switch (value) {
        case HandleType::FileMapping:      return u"Section";
        case HandleType::File:
        case HandleType::Pipe:
        case HandleType::Mailslot:
        case HandleType::ConsoleInput:
        case HandleType::ConsoleOutput:    return u"File";
        case HandleType::Process:          return u"Process";
        case HandleType::Thread:           return u"Thread";
        case HandleType::Event:            return u"Event";
        case HandleType::Mutex:            return u"Mutant";
        case HandleType::Semaphore:        return u"Semaphore";
        case HandleType::Registry:         return u"Key";
        case HandleType::Timer:            return u"Timer";
        case HandleType::Token:            return u"Token";
        case HandleType::Job:              return u"Job";
        case HandleType::HidDevice:        return u"File";
        case HandleType::Device:           return u"Device";
        case HandleType::IoCompletionPort: return u"IoCompletion";
        case HandleType::Heap:             return u"Heap";
        case HandleType::Module:           return u"Section";
        case HandleType::DebugObject:      return u"DebugObject";
        case HandleType::Directory:        return u"Directory";
        case HandleType::SymbolicLink:     return u"SymbolicLink";
        default:                           return {};
    }
}

const std::array<u8, 40>* nt_object_type_constants(std::u16string_view type_name) noexcept {
    static constexpr std::pair<std::u16string_view, std::array<u8, 40>> kTypeConstants[] = {
#include "winapi/system/ntdll/nt_object_type_constants_generated.inc"
    };
    for (const auto& [name, bytes] : kTypeConstants) {
        if (name == type_name) return &bytes;
    }
    return nullptr;
}

} // namespace vitreo::winapi::ntdll
