// SPDX-License-Identifier: LGPL-2.1-only
/// @file scrrun.cpp
/// @brief Scripting.Dictionary and Scripting.FileSystemObject (scrrun.hpp).
///
/// Failures are the FACILITY_CONTROL HRESULTs scrrun returns (CTL_E_*):
/// 0x800A0035 file not found (53), 0x800A004C path not found (76),
/// 0x800A003A file already exists (58), 0x800A0046 permission denied (70),
/// 0x800A01C9 key already associated (457), 0x800A802B element not found
/// (32811), 0x800A0005 invalid argument (5), 0x800A0036 bad file mode (54),
/// 0x800A003E input past end of file (62); VBScript reports them with its
/// own messages (measured: objects.vbs).

#include "winapi/script/scrrun/scrrun.hpp"
#include "winapi/script/vbscript/vbs_convert.hpp"
#include "winapi/script/vbscript/vbs_hostobj.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <random>
#include <unordered_map>

namespace vitreo::winapi::scrrun {

using vbscript::Args;
using vbscript::HostObject;
using vbscript::HRESULT;
using vbscript::Value;
namespace hr = vbscript::hr;
namespace vt = vbscript::vt;

namespace {

struct MemberRow {
    const char* iface;
    i32 dispid;
    int kind;
    const char16_t* name;
    int params;
    int required;  ///< arguments that are neither [optional] nor [retval]
    const char16_t* param_names;
};
const MemberRow kMembers[] = {
#include "winapi/script/scrrun/scrrun_members.inc"
};

using Impl = std::function<HRESULT(Args&, Value&)>;
using ImplMap = std::unordered_map<std::u16string, Impl>;

const vbscript::LocaleInfo& loc() { return vbscript::LocaleInfo::en_us(); }
Value av(Args& a, usize i) { return vbscript::argument_value(a[i]); }
std::u16string sarg(Args& a, usize i) { return vbscript::to_bstr(av(a, i), loc()); }
i32 iarg(Args& a, usize i) { return vbscript::to_long(av(a, i), loc()); }
bool opt(Args& a, usize i) { return HostObject::present(a, i); }
bool barg(Args& a, usize i, bool def) { return opt(a, i) ? vbscript::to_bool(av(a, i), loc()) : def; }
/// A Dictionary key argument: an object is its own key (identity).
Value karg(Args& a, usize i) { return a[i].is_object() ? a[i] : av(a, i); }

constexpr HRESULT ctl(u32 n) { return hr::control(n); }
constexpr u32 kFileNotFound = 53, kBadFileMode = 54, kFileExists = 58, kInputPastEnd = 62, kPermissionDenied = 70,
              kPathNotFound = 76, kBadFileName = 52, kDiskFull = 61, kDiskNotReady = 71, kKeyExists = 457,
              kElementNotFound = 32811, kInvalidCall = 5, kDeviceUnavailable = 68;

/// A Win32 error as the CTL_E number scrrun reports.
HRESULT win32_error(u32 e, u32 fallback = kPathNotFound) {
    switch (e) {
    case 2: return ctl(kFileNotFound);            // ERROR_FILE_NOT_FOUND
    case 3: return ctl(kPathNotFound);            // ERROR_PATH_NOT_FOUND
    case 5: case 32: case 33: return ctl(kPermissionDenied);  // ACCESS_DENIED, SHARING/LOCK_VIOLATION
    case 15: return ctl(kDeviceUnavailable);      // ERROR_INVALID_DRIVE
    case 21: return ctl(kDiskNotReady);           // ERROR_NOT_READY
    case 80: case 183: return ctl(kFileExists);   // ERROR_FILE_EXISTS / ERROR_ALREADY_EXISTS
    case 112: return ctl(kDiskFull);              // ERROR_DISK_FULL
    case 123: case 161: return ctl(kBadFileName); // ERROR_INVALID_NAME / ERROR_BAD_PATHNAME
    default: return ctl(fallback);
    }
}

class TableObject : public HostObject {
public:
    explicit TableObject(std::u16string type) : HostObject(std::move(type)) {}
    void bind(const char* iface, const ImplMap& impl) {
        for (const MemberRow& row : kMembers) {
            if (std::strcmp(row.iface, iface) != 0) continue;
            const std::u16string key = std::u16string(row.name) + u"/" + vbscript::to_u16(std::to_string(row.kind));
            const u16 flags = row.kind == 1 ? vbscript::DISPATCH_METHOD
                              : row.kind == 2 ? static_cast<u16>(vbscript::DISPATCH_PROPERTYGET | vbscript::DISPATCH_METHOD)
                                              : static_cast<u16>(row.kind);
            const i32 max = (row.kind == 4 || row.kind == 8) ? row.params - 1 : row.params;
            const i32 need = row.required;
            auto it = impl.find(key);
            if (it == impl.end()) {
                const std::string what = std::string(iface) + "." + vbscript::to_utf8(row.name);
                member(row.dispid, row.name, flags, [what](u16, Args&, Value&) -> HRESULT {
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED scrrun!%s\n", what.c_str());
                    return hr::E_NOTIMPL;
                }, max);
                continue;
            }
            Impl fn = it->second;
            member(row.dispid, row.name, flags, [fn, need](u16, Args& a, Value& out) {
                if (static_cast<i32>(a.size()) < need) return hr::DISP_E_BADPARAMCOUNT;
                return fn(a, out);
            }, max);
        }
    }
};

class VectorEnum final : public vbscript::Enumerator {
public:
    explicit VectorEnum(std::vector<Value> v) : v_(std::move(v)) {}
    HRESULT next(Value& out) override {
        if (i_ >= v_.size()) return hr::S_FALSE;
        out = v_[i_++];
        return hr::S_OK;
    }

private:
    std::vector<Value> v_;
    usize i_{0};
};

Value enumerator(std::vector<Value> items) {
    Value v;
    v.type = vt::Unknown;
    v.obj = std::make_shared<VectorEnum>(std::move(items));
    return v;
}

// ---- Dictionary -----------------------------------------------------------------------

class Dictionary final : public TableObject {
public:
    Dictionary() : TableObject(u"Dictionary") {
        ImplMap m;
        m[u"Item/2"] = [this](Args& a, Value& out) {
            auto it = find(karg(a, 0));
            // Reading a missing key adds it with an Empty item (measured).
            if (it == entries_.end()) {
                entries_.push_back({key_of(karg(a, 0)), Value::empty()});
                out = Value::empty();
                return hr::S_OK;
            }
            out = it->second;
            return hr::S_OK;
        };
        const Impl put = [this](Args& a, Value&) {
            Value item = a[a.size() - 1];
            item.literal = false;
            auto it = find(karg(a, 0));
            if (it == entries_.end()) entries_.push_back({key_of(karg(a, 0)), std::move(item)});
            else it->second = std::move(item);
            return hr::S_OK;
        };
        m[u"Item/4"] = put;
        m[u"Item/8"] = put;
        m[u"Add/1"] = [this](Args& a, Value&) {
            if (find(karg(a, 0)) != entries_.end()) return ctl(kKeyExists);
            Value item = a[1];
            item.literal = false;
            entries_.push_back({key_of(karg(a, 0)), std::move(item)});
            return hr::S_OK;
        };
        m[u"Count/2"] = [this](Args&, Value& out) {
            out = Value::i4(static_cast<i32>(entries_.size()));
            return hr::S_OK;
        };
        m[u"Exists/1"] = [this](Args& a, Value& out) {
            out = Value::boolean(find(karg(a, 0)) != entries_.end());
            return hr::S_OK;
        };
        m[u"Items/1"] = [this](Args&, Value& out) {
            std::vector<Value> v;
            for (auto& e : entries_) v.push_back(e.second);
            out = Value::array(vbscript::SafeArray::vector(std::move(v)));
            return hr::S_OK;
        };
        m[u"Keys/1"] = [this](Args&, Value& out) {
            std::vector<Value> v;
            for (auto& e : entries_) v.push_back(e.first);
            out = Value::array(vbscript::SafeArray::vector(std::move(v)));
            return hr::S_OK;
        };
        m[u"Key/4"] = [this](Args& a, Value&) {
            auto it = find(karg(a, 0));
            if (it == entries_.end()) return ctl(kElementNotFound);
            const Value nk = key_of(karg(a, a.size() - 1));
            auto other = find(nk);
            if (other != entries_.end() && other != it) return ctl(kKeyExists);
            it->first = nk;
            return hr::S_OK;
        };
        m[u"Remove/1"] = [this](Args& a, Value&) {
            auto it = find(karg(a, 0));
            if (it == entries_.end()) return ctl(kElementNotFound);
            entries_.erase(it);
            return hr::S_OK;
        };
        m[u"RemoveAll/1"] = [this](Args&, Value&) {
            entries_.clear();
            return hr::S_OK;
        };
        m[u"CompareMode/2"] = [this](Args&, Value& out) {
            out = Value::i4(mode_);
            return hr::S_OK;
        };
        m[u"CompareMode/4"] = [this](Args& a, Value&) {
            // Only an empty dictionary changes its mode (measured: 5).
            if (!entries_.empty()) return ctl(kInvalidCall);
            const i32 mode = iarg(a, 0);
            if (mode < 0) return ctl(kInvalidCall);
            mode_ = mode;
            return hr::S_OK;
        };
        m[u"_NewEnum/1"] = [this](Args&, Value& out) {
            std::vector<Value> v;
            for (auto& e : entries_) v.push_back(e.first);
            out = enumerator(std::move(v));
            return hr::S_OK;
        };
        bind("IDictionary", m);
    }

private:
    using Entry = std::pair<Value, Value>;

    /// A key as stored: objects keep their identity, everything else its
    /// value.
    static Value key_of(const Value& v) {
        Value k = v;
        k.literal = false;
        if (k.is_array()) vbscript::raise(vbscript::err::TypeMismatch);
        return k;
    }

    bool same(const Value& a, const Value& b) const {
        if (a.is_object() || b.is_object()) {
            if (!(a.is_object() && b.is_object())) return false;
            const void* ia = a.obj ? a.obj->identity() : nullptr;
            const void* ib = b.obj ? b.obj->identity() : nullptr;
            return ia == ib;
        }
        if (a.is_string() || b.is_string()) {
            if (!(a.is_string() && b.is_string())) return false;
            if (mode_ == 0) return a.str == b.str;
            return vbscript::upper(a.str) == vbscript::upper(b.str);
        }
        if (a.is_empty() || b.is_empty() || a.is_null() || b.is_null()) return a.type == b.type;
        try {
            return vbscript::to_r8(a, loc()) == vbscript::to_r8(b, loc());
        } catch (...) {
            return false;
        }
    }

    std::vector<Entry>::iterator find(const Value& key) {
        const Value k = key.is_object() ? key : key;
        return std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return same(e.first, k); });
    }

    std::vector<Entry> entries_;
    i32 mode_{0};
};

// ---- paths ------------------------------------------------------------------------------

bool sep(char16_t c) { return c == u'\\' || c == u'/'; }

/// "C:" / "\\server\share" of a path ("" when none).
std::u16string drive_of(const std::u16string& p) {
    if (p.size() >= 2 && p[1] == u':') return p.substr(0, 2);
    if (p.size() >= 2 && sep(p[0]) && sep(p[1])) {
        usize i = 2;
        while (i < p.size() && !sep(p[i])) ++i;
        if (i >= p.size()) return p;
        ++i;
        while (i < p.size() && !sep(p[i])) ++i;
        return p.substr(0, i);
    }
    return {};
}

std::u16string strip_trailing(std::u16string p) {
    const usize root = drive_of(p).size();
    while (p.size() > root + 1 && sep(p.back())) p.pop_back();
    if (p.size() == root + 1 && sep(p.back()) && root == 0) return p;
    return p;
}

std::u16string file_name(const std::u16string& path) {
    std::u16string p = path;
    const usize root = drive_of(p).size();
    while (p.size() > root && sep(p.back())) p.pop_back();
    if (p.size() <= root) return {};
    const usize s = p.find_last_of(u"\\/");
    std::u16string leaf = s == std::u16string::npos ? p.substr(root) : p.substr(s + 1);
    if (s == std::u16string::npos && root != 0) leaf = p.substr(root);
    return leaf;
}

std::u16string parent_of(const std::u16string& path) {
    std::u16string p = path;
    const usize root = drive_of(p).size();
    while (p.size() > root && sep(p.back())) p.pop_back();
    const usize s = p.find_last_of(u"\\/");
    if (s == std::u16string::npos || s < root) return root != 0 && p.size() > root ? p.substr(0, root) : std::u16string();
    std::u16string parent = p.substr(0, s);
    while (parent.size() > root && sep(parent.back())) parent.pop_back();
    if (parent.size() == root && s >= root) parent = p.substr(0, s + (s == root ? 1 : 0));
    return parent;
}

std::u16string base_name(const std::u16string& path) {
    const std::u16string leaf = file_name(path);
    const usize dot = leaf.rfind(u'.');
    return dot == std::u16string::npos ? leaf : leaf.substr(0, dot);
}

std::u16string extension_name(const std::u16string& path) {
    const std::u16string leaf = file_name(path);
    const usize dot = leaf.rfind(u'.');
    return dot == std::u16string::npos ? std::u16string() : leaf.substr(dot + 1);
}

std::u16string join(const std::u16string& a, const std::u16string& b) {
    if (a.empty()) return b;
    if (sep(a.back()) || a.back() == u':' || (!b.empty() && sep(b[0]))) return a + b;
    return a + u"\\" + b;
}

bool has_wildcard(const std::u16string& s) { return s.find_first_of(u"*?") != std::u16string::npos; }

/// DOS wildcard match of a file name (case-insensitive).
bool wild_match(std::u16string_view pat, std::u16string_view name) {
    if (pat.empty()) return name.empty();
    if (pat[0] == u'*') {
        for (usize i = 0; i <= name.size(); ++i)
            if (wild_match(pat.substr(1), name.substr(i))) return true;
        return false;
    }
    if (name.empty()) return false;
    if (pat[0] == u'?' || vbscript::upper(pat.substr(0, 1)) == vbscript::upper(name.substr(0, 1)))
        return wild_match(pat.substr(1), name.substr(1));
    return false;
}

constexpr u32 kAttrReadOnly = 0x1, kAttrDirectory = 0x10, kAttrNormal = 0x80, kAttrReparse = 0x400,
              kAttrCompressed = 0x800;

/// FileAttribute as FSO reports it (Normal = 0; Alias = reparse point).
i32 fso_attributes(u32 a) {
    i32 r = static_cast<i32>(a & 0x3F);
    if ((a & kAttrReparse) != 0) r |= 1024;
    if ((a & kAttrCompressed) != 0) r |= 2048;
    return r;
}

Value size_value(u64 n) {
    if (n <= 0x7FFFFFFF) return Value::i4(static_cast<i32>(n));
    return Value::r8(static_cast<double>(n));
}

struct Ctx {
    FsPort& fs;
};
using CtxRef = std::shared_ptr<Ctx>;

ObjectRef make_file(CtxRef c, std::u16string path);
ObjectRef make_folder(CtxRef c, std::u16string path);
ObjectRef make_drive(CtxRef c, std::u16string root);

// ---- TextStream -------------------------------------------------------------------

constexpr i32 kForReading = 1, kForWriting = 2, kForAppending = 8;

class TextStream final : public TableObject {
public:
    /// @p handle is open for @p mode; @p unicode: UTF-16LE text.
    TextStream(CtxRef c, u64 handle, i32 mode, bool unicode, bool owned)
        : TableObject(u"TextStream"), c_(std::move(c)), h_(handle), mode_(mode), unicode_(unicode), owned_(owned) {
        if (mode_ == kForReading) load();
        ImplMap m;
        m[u"Line/2"] = [this](Args&, Value& out) {
            out = Value::i4(line_);
            return hr::S_OK;
        };
        m[u"Column/2"] = [this](Args&, Value& out) {
            out = Value::i4(column_);
            return hr::S_OK;
        };
        m[u"AtEndOfStream/2"] = [this](Args&, Value& out) {
            if (mode_ != kForReading) return ctl(kBadFileMode);
            out = Value::boolean(pos_ >= text_.size());
            return hr::S_OK;
        };
        m[u"AtEndOfLine/2"] = [this](Args&, Value& out) {
            if (mode_ != kForReading) return ctl(kBadFileMode);
            out = Value::boolean(pos_ >= text_.size() || text_[pos_] == u'\r' || text_[pos_] == u'\n');
            return hr::S_OK;
        };
        m[u"Read/1"] = [this](Args& a, Value& out) {
            if (mode_ != kForReading) return ctl(kBadFileMode);
            const i32 n = iarg(a, 0);
            if (n < 0) return ctl(kInvalidCall);
            if (pos_ >= text_.size() && n > 0) return ctl(kInputPastEnd);
            std::u16string s;
            for (i32 k = 0; k < n && pos_ < text_.size(); ++k) s.push_back(take());
            out = Value::string(s);
            return hr::S_OK;
        };
        m[u"ReadLine/1"] = [this](Args&, Value& out) {
            if (mode_ != kForReading) return ctl(kBadFileMode);
            if (pos_ >= text_.size()) return ctl(kInputPastEnd);
            out = Value::string(read_line());
            return hr::S_OK;
        };
        m[u"ReadAll/1"] = [this](Args&, Value& out) {
            if (mode_ != kForReading) return ctl(kBadFileMode);
            if (pos_ >= text_.size()) return ctl(kInputPastEnd);
            std::u16string s;
            while (pos_ < text_.size()) s.push_back(take());
            out = Value::string(s);
            return hr::S_OK;
        };
        m[u"Skip/1"] = [this](Args& a, Value&) {
            if (mode_ != kForReading) return ctl(kBadFileMode);
            const i32 n = iarg(a, 0);
            for (i32 k = 0; k < n && pos_ < text_.size(); ++k) (void)take();
            return hr::S_OK;
        };
        m[u"SkipLine/1"] = [this](Args&, Value&) {
            if (mode_ != kForReading) return ctl(kBadFileMode);
            if (pos_ >= text_.size()) return ctl(kInputPastEnd);
            (void)read_line();
            return hr::S_OK;
        };
        m[u"Write/1"] = [this](Args& a, Value&) { return put(sarg(a, 0)); };
        m[u"WriteLine/1"] = [this](Args& a, Value&) { return put((opt(a, 0) ? sarg(a, 0) : std::u16string()) + u"\r\n"); };
        m[u"WriteBlankLines/1"] = [this](Args& a, Value&) {
            const i32 n = iarg(a, 0);
            if (n < 0) return ctl(kInvalidCall);
            std::u16string s;
            for (i32 k = 0; k < n; ++k) s += u"\r\n";
            return put(s);
        };
        m[u"Close/1"] = [this](Args&, Value&) {
            close();
            return hr::S_OK;
        };
        bind("ITextStream", m);
    }
    ~TextStream() override { close(); }

private:
    void load() {
        std::vector<u8> bytes;
        for (;;) {
            auto chunk = c_->fs.read(h_, 0x10000);
            if (!chunk || chunk->empty()) break;
            bytes.insert(bytes.end(), chunk->begin(), chunk->end());
        }
        if (unicode_) {
            usize i = bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE ? 2 : 0;
            for (; i + 1 < bytes.size(); i += 2) text_.push_back(static_cast<char16_t>(bytes[i] | (bytes[i + 1] << 8)));
        } else {
            std::u16string out(bytes.size() + 1, u'\0');
            auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0, bytes.data(), bytes.size(),
                                                  reinterpret_cast<u16*>(out.data()), out.size());
            out.resize(r.count);
            text_ = std::move(out);
        }
    }
    char16_t take() {
        const char16_t ch = text_[pos_++];
        if (ch == u'\n') {
            ++line_;
            column_ = 1;
        } else {
            ++column_;
        }
        return ch;
    }
    std::u16string read_line() {
        std::u16string s;
        while (pos_ < text_.size()) {
            const char16_t ch = text_[pos_];
            if (ch == u'\n') {
                (void)take();
                break;
            }
            if (ch == u'\r' && pos_ + 1 < text_.size() && text_[pos_ + 1] == u'\n') {
                ++pos_;
                ++column_;
                (void)take();
                break;
            }
            s.push_back(take());
        }
        return s;
    }
    HRESULT put(const std::u16string& s) {
        if (mode_ == kForReading || h_ == 0) return ctl(kBadFileMode);
        std::vector<u8> bytes;
        if (unicode_) {
            for (char16_t ch : s) {
                bytes.push_back(static_cast<u8>(ch & 0xFF));
                bytes.push_back(static_cast<u8>(ch >> 8));
            }
        } else {
            bytes.resize(s.size() * 2 + 4);
            auto r = codepage::wide_to_multi_byte(codepage::ansi_code_page(), 0, reinterpret_cast<const u16*>(s.data()),
                                                  s.size(), bytes.data(), bytes.size(), nullptr, false);
            bytes.resize(r.count);
        }
        for (char16_t ch : s) {
            if (ch == u'\n') {
                ++line_;
                column_ = 1;
            } else if (ch != u'\r') {
                ++column_;
            }
        }
        if (!bytes.empty() && !c_->fs.write(h_, bytes)) return win32_error(c_->fs.last_error(), kPermissionDenied);
        return hr::S_OK;
    }
    void close() {
        if (h_ != 0 && owned_) c_->fs.close(h_);
        h_ = 0;
    }

    CtxRef c_;
    u64 h_;
    i32 mode_;
    bool unicode_;
    bool owned_;
    std::u16string text_;
    usize pos_{0};
    i32 line_{1};
    i32 column_{1};
};

/// OpenTextFile / OpenAsTextStream / CreateTextFile.
HRESULT open_stream(CtxRef c, const std::u16string& path, i32 mode, bool create, i32 format, bool overwrite, bool creating,
                    Value& out) {
    constexpr u32 GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
    constexpr u32 CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4;
    if (mode != kForReading && mode != kForWriting && mode != kForAppending) return ctl(kInvalidCall);
    // Tristate: TristateTrue (-1) Unicode, TristateFalse (0) ASCII,
    // TristateUseDefault (-2) the system default (ASCII).
    bool unicode = format == -1;
    u32 disposition;
    if (creating) disposition = overwrite ? CREATE_ALWAYS : CREATE_NEW;
    else if (mode == kForReading) disposition = create ? OPEN_ALWAYS : OPEN_EXISTING;
    else if (mode == kForWriting) disposition = create ? CREATE_ALWAYS : OPEN_EXISTING;
    else disposition = create ? OPEN_ALWAYS : OPEN_EXISTING;
    const u32 access = mode == kForReading ? GENERIC_READ : GENERIC_WRITE;
    const u64 h = c->fs.open(path, access, FILE_SHARE_READ | (mode == kForReading ? FILE_SHARE_WRITE : 0), disposition);
    if (h == 0) return win32_error(c->fs.last_error(), kFileNotFound);
    if (mode == kForWriting && !creating && !create) {
        // ForWriting truncates an existing file.
        c->fs.close(h);
        const u64 t = c->fs.open(path, access, FILE_SHARE_READ, CREATE_ALWAYS);
        if (t == 0) return win32_error(c->fs.last_error(), kPermissionDenied);
        out = Value::object(std::make_shared<TextStream>(c, t, mode, unicode, true));
        if (unicode) (void)c->fs.write(t, {0xFF, 0xFE});
        return hr::S_OK;
    }
    if (mode == kForAppending) (void)c->fs.seek_end(h);
    auto ts = std::make_shared<TextStream>(c, h, mode, unicode, true);
    if (unicode && (creating || mode == kForWriting)) (void)c->fs.write(h, {0xFF, 0xFE});
    out = Value::object(ts);
    return hr::S_OK;
}

// ---- File / Folder / Drive --------------------------------------------------------------

/// Members File and Folder share (IFile / IFolder).
void item_members(ImplMap& m, CtxRef c, std::shared_ptr<std::u16string> path, bool folder) {
    m[u"Path/2"] = [path](Args&, Value& out) {
        out = Value::string(*path);
        return hr::S_OK;
    };
    m[u"Name/2"] = [path](Args&, Value& out) {
        out = Value::string(file_name(*path));
        return hr::S_OK;
    };
    m[u"Name/4"] = [c, path](Args& a, Value&) {
        const std::u16string to = join(parent_of(*path), sarg(a, a.size() - 1));
        if (!c->fs.move_file(*path, to)) return win32_error(c->fs.last_error());
        *path = to;
        return hr::S_OK;
    };
    m[u"ShortPath/2"] = [c, path](Args&, Value& out) {
        out = Value::string(c->fs.short_path(*path));
        return hr::S_OK;
    };
    m[u"ShortName/2"] = [c, path](Args&, Value& out) {
        out = Value::string(file_name(c->fs.short_path(*path)));
        return hr::S_OK;
    };
    m[u"Drive/2"] = [c, path](Args&, Value& out) {
        out = Value::object(make_drive(c, drive_of(*path)));
        return hr::S_OK;
    };
    m[u"ParentFolder/2"] = [c, path](Args&, Value& out) {
        const std::u16string p = parent_of(*path);
        out = p.empty() ? Value::nothing() : Value::object(make_folder(c, p));
        return hr::S_OK;
    };
    m[u"Attributes/2"] = [c, path](Args&, Value& out) {
        auto at = c->fs.attributes(*path);
        if (!at) return win32_error(c->fs.last_error(), kFileNotFound);
        out = Value::i4(fso_attributes(*at));
        return hr::S_OK;
    };
    m[u"Attributes/4"] = [c, path, folder](Args& a, Value&) {
        // Only ReadOnly, Hidden, System and Archive can be set.
        const u32 v = static_cast<u32>(iarg(a, a.size() - 1)) & 0x27u;
        const u32 set = v == 0 && !folder ? kAttrNormal : v;
        if (!c->fs.set_attributes(*path, set)) return win32_error(c->fs.last_error(), kPermissionDenied);
        return hr::S_OK;
    };
    auto date = [c, path](u64 FsPort::Entry::*field) {
        return [c, path, field](Args&, Value& out) {
            auto e = c->fs.stat(strip_trailing(*path));
            if (!e) return win32_error(c->fs.last_error(), kFileNotFound);
            out = Value::date(c->fs.local_date((*e).*field));
            return hr::S_OK;
        };
    };
    m[u"DateCreated/2"] = date(&FsPort::Entry::created);
    m[u"DateLastModified/2"] = date(&FsPort::Entry::written);
    m[u"DateLastAccessed/2"] = date(&FsPort::Entry::accessed);
    m[u"Type/2"] = [c, path](Args&, Value& out) {
        auto at = c->fs.attributes(*path);
        out = Value::string(c->fs.type_name(*path, at.value_or(0)));
        return hr::S_OK;
    };
}

u64 folder_size(FsPort& fs, const std::u16string& dir, int depth = 0) {
    if (depth > 64) return 0;
    u64 total = 0;
    for (const FsPort::Entry& e : fs.list(dir)) {
        if ((e.attributes & kAttrDirectory) != 0) total += folder_size(fs, join(dir, e.name), depth + 1);
        else total += e.size;
    }
    return total;
}

/// CopyFile / MoveFile / DeleteFile over a wildcard source; DeleteFolder,
/// CopyFolder, MoveFolder recursively.
HRESULT delete_tree(FsPort& fs, const std::u16string& dir, bool force) {
    for (const FsPort::Entry& e : fs.list(dir)) {
        const std::u16string p = join(dir, e.name);
        if ((e.attributes & kAttrDirectory) != 0) {
            const HRESULT h = delete_tree(fs, p, force);
            if (hr::failed(h)) return h;
            continue;
        }
        if ((e.attributes & kAttrReadOnly) != 0) {
            if (!force) return ctl(kPermissionDenied);
            (void)fs.set_attributes(p, kAttrNormal);
        }
        if (!fs.delete_file(p)) return win32_error(fs.last_error(), kPermissionDenied);
    }
    if (force) (void)fs.set_attributes(dir, kAttrDirectory);
    if (!fs.remove_directory(dir)) return win32_error(fs.last_error(), kPermissionDenied);
    return hr::S_OK;
}

HRESULT copy_tree(FsPort& fs, const std::u16string& from, const std::u16string& to, bool overwrite) {
    if (!fs.attributes(to) && !fs.create_directory(to)) return win32_error(fs.last_error());
    for (const FsPort::Entry& e : fs.list(from)) {
        const std::u16string s = join(from, e.name), d = join(to, e.name);
        if ((e.attributes & kAttrDirectory) != 0) {
            const HRESULT h = copy_tree(fs, s, d, overwrite);
            if (hr::failed(h)) return h;
        } else if (!fs.copy_file(s, d, !overwrite)) {
            return win32_error(fs.last_error(), kFileExists);
        }
    }
    return hr::S_OK;
}

/// Sources a file/folder spec names (the last component may hold
/// wildcards).
std::vector<std::u16string> expand(FsPort& fs, const std::u16string& spec, bool folders) {
    std::vector<std::u16string> out;
    if (!has_wildcard(file_name(spec))) {
        auto at = fs.attributes(spec);
        if (at && (((*at & kAttrDirectory) != 0) == folders)) out.push_back(spec);
        return out;
    }
    const std::u16string dir = parent_of(spec);
    const std::u16string pat = file_name(spec);
    for (const FsPort::Entry& e : fs.list(dir.empty() ? u"." : dir))
        if (((e.attributes & kAttrDirectory) != 0) == folders && wild_match(pat, e.name)) out.push_back(join(dir, e.name));
    return out;
}

ObjectRef make_file(CtxRef c, std::u16string p) {
    auto o = std::make_shared<TableObject>(u"File");
    auto path = std::make_shared<std::u16string>(std::move(p));
    ImplMap m;
    item_members(m, c, path, false);
    m[u"Size/2"] = [c, path](Args&, Value& out) {
        auto e = c->fs.stat(*path);
        if (!e) return win32_error(c->fs.last_error(), kFileNotFound);
        out = size_value(e->size);
        return hr::S_OK;
    };
    m[u"Delete/1"] = [c, path](Args& a, Value&) {
        const bool force = barg(a, 0, false);
        auto at = c->fs.attributes(*path);
        if (!at) return win32_error(c->fs.last_error(), kFileNotFound);
        if ((*at & kAttrReadOnly) != 0) {
            if (!force) return ctl(kPermissionDenied);
            (void)c->fs.set_attributes(*path, kAttrNormal);
        }
        if (!c->fs.delete_file(*path)) return win32_error(c->fs.last_error(), kPermissionDenied);
        return hr::S_OK;
    };
    m[u"Copy/1"] = [c, path](Args& a, Value&) {
        std::u16string to = sarg(a, 0);
        if (!to.empty() && sep(to.back())) to += file_name(*path);
        if (!c->fs.copy_file(*path, to, !barg(a, 1, true))) return win32_error(c->fs.last_error(), kFileExists);
        return hr::S_OK;
    };
    m[u"Move/1"] = [c, path](Args& a, Value&) {
        std::u16string to = sarg(a, 0);
        if (!to.empty() && sep(to.back())) to += file_name(*path);
        if (!c->fs.move_file(*path, to)) return win32_error(c->fs.last_error(), kFileExists);
        *path = c->fs.full_path(to);
        return hr::S_OK;
    };
    m[u"OpenAsTextStream/1"] = [c, path](Args& a, Value& out) {
        return open_stream(c, *path, opt(a, 0) ? iarg(a, 0) : kForReading, false, opt(a, 1) ? iarg(a, 1) : 0, false, false,
                           out);
    };
    o->bind("IFile", m);
    return o;
}

ObjectRef make_collection(const char* iface, std::vector<std::pair<std::u16string, ObjectRef>> items,
                          std::function<HRESULT(Args&, Value&)> add = {}) {
    const std::string i(iface);
    auto o = std::make_shared<TableObject>(i == "IFileCollection" ? u"Files" : i == "IFolderCollection" ? u"Folders" : u"Drives");
    auto list = std::make_shared<std::vector<std::pair<std::u16string, ObjectRef>>>(std::move(items));
    ImplMap m;
    m[u"Item/2"] = [list](Args& a, Value& out) {
        const Value k = av(a, 0);
        if (k.is_string()) {
            for (auto& [name, obj] : *list)
                if (vbscript::upper(name) == vbscript::upper(k.str)) {
                    out = Value::object(obj);
                    return hr::S_OK;
                }
            return ctl(kPathNotFound);
        }
        return ctl(kInvalidCall);
    };
    m[u"Count/2"] = [list](Args&, Value& out) {
        out = Value::i4(static_cast<i32>(list->size()));
        return hr::S_OK;
    };
    m[u"_NewEnum/2"] = [list](Args&, Value& out) {
        std::vector<Value> v;
        for (auto& e : *list) v.push_back(Value::object(e.second));
        out = enumerator(std::move(v));
        return hr::S_OK;
    };
    if (add) m[u"Add/1"] = add;
    o->bind(iface, m);
    return o;
}

ObjectRef make_folder(CtxRef c, std::u16string p) {
    auto o = std::make_shared<TableObject>(u"Folder");
    auto path = std::make_shared<std::u16string>(std::move(p));
    ImplMap m;
    item_members(m, c, path, true);
    m[u"IsRootFolder/2"] = [path](Args&, Value& out) {
        const std::u16string d = drive_of(*path);
        out = Value::boolean(path->size() <= d.size() + 1);
        return hr::S_OK;
    };
    m[u"Size/2"] = [c, path](Args&, Value& out) {
        out = size_value(folder_size(c->fs, *path));
        return hr::S_OK;
    };
    m[u"Files/2"] = [c, path](Args&, Value& out) {
        std::vector<std::pair<std::u16string, ObjectRef>> items;
        for (const FsPort::Entry& e : c->fs.list(*path))
            if ((e.attributes & kAttrDirectory) == 0) items.emplace_back(e.name, make_file(c, join(*path, e.name)));
        out = Value::object(make_collection("IFileCollection", std::move(items)));
        return hr::S_OK;
    };
    m[u"SubFolders/2"] = [c, path](Args&, Value& out) {
        std::vector<std::pair<std::u16string, ObjectRef>> items;
        for (const FsPort::Entry& e : c->fs.list(*path))
            if ((e.attributes & kAttrDirectory) != 0) items.emplace_back(e.name, make_folder(c, join(*path, e.name)));
        out = Value::object(make_collection("IFolderCollection", std::move(items), [c, path](Args& a, Value& r) {
            const std::u16string p = join(*path, sarg(a, 0));
            if (!c->fs.create_directory(p)) return win32_error(c->fs.last_error(), kFileExists);
            r = Value::object(make_folder(c, p));
            return hr::S_OK;
        }));
        return hr::S_OK;
    };
    m[u"Delete/1"] = [c, path](Args& a, Value&) { return delete_tree(c->fs, *path, barg(a, 0, false)); };
    m[u"Copy/1"] = [c, path](Args& a, Value&) { return copy_tree(c->fs, *path, sarg(a, 0), barg(a, 1, true)); };
    m[u"Move/1"] = [c, path](Args& a, Value&) {
        const std::u16string to = sarg(a, 0);
        if (!c->fs.move_file(*path, to)) return win32_error(c->fs.last_error(), kFileExists);
        *path = c->fs.full_path(to);
        return hr::S_OK;
    };
    m[u"CreateTextFile/1"] = [c, path](Args& a, Value& out) {
        return open_stream(c, join(*path, sarg(a, 0)), kForWriting, true, barg(a, 2, false) ? -1 : 0, barg(a, 1, true), true,
                           out);
    };
    o->bind("IFolder", m);
    return o;
}

ObjectRef make_drive(CtxRef c, std::u16string d) {
    auto o = std::make_shared<TableObject>(u"Drive");
    auto spec = std::make_shared<std::u16string>(std::move(d));
    auto root = [spec] { return *spec + u"\\"; };
    ImplMap m;
    m[u"Path/2"] = [spec](Args&, Value& out) {
        out = Value::string(*spec);
        return hr::S_OK;
    };
    m[u"DriveLetter/2"] = [spec](Args&, Value& out) {
        out = Value::string(spec->size() >= 2 && (*spec)[1] == u':' ? spec->substr(0, 1) : std::u16string());
        return hr::S_OK;
    };
    m[u"ShareName/2"] = [spec](Args&, Value& out) {
        out = Value::string(spec->size() >= 2 && (*spec)[1] == u':' ? std::u16string() : *spec);
        return hr::S_OK;
    };
    m[u"DriveType/2"] = [c, root](Args&, Value& out) {
        // GetDriveType: DRIVE_UNKNOWN 0, NO_ROOT_DIR 1, REMOVABLE 2, FIXED 3,
        // REMOTE 4, CDROM 5, RAMDISK 6; DriveTypeConst: Unknown 0,
        // Removable 1, Fixed 2, Remote 3, CDRom 4, RamDisk 5.
        const u32 t = c->fs.drive_type(root());
        out = Value::i4(t >= 2 ? static_cast<i32>(t - 1) : 0);
        return hr::S_OK;
    };
    m[u"RootFolder/2"] = [c, root](Args&, Value& out) {
        out = Value::object(make_folder(c, root()));
        return hr::S_OK;
    };
    auto space = [c, root](int which) {
        return [c, root, which](Args&, Value& out) {
            u64 avail = 0, total = 0, free = 0;
            if (!c->fs.free_space(root(), avail, total, free)) return ctl(kDiskNotReady);
            const u64 v = which == 0 ? avail : which == 1 ? free : total;
            out = Value::r8(static_cast<double>(v));
            return hr::S_OK;
        };
    };
    m[u"AvailableSpace/2"] = space(0);
    m[u"FreeSpace/2"] = space(1);
    m[u"TotalSize/2"] = space(2);
    auto vol = [c, root](int which) {
        return [c, root, which](Args&, Value& out) {
            std::u16string name, fsname;
            u32 serial = 0;
            if (!c->fs.volume(root(), name, serial, fsname)) return ctl(kDiskNotReady);
            if (which == 0) out = Value::string(name);
            else if (which == 1) out = Value::string(fsname);
            else out = Value::i4(static_cast<i32>(serial));
            return hr::S_OK;
        };
    };
    m[u"VolumeName/2"] = vol(0);
    m[u"FileSystem/2"] = vol(1);
    m[u"SerialNumber/2"] = vol(2);
    m[u"VolumeName/4"] = [c, root](Args& a, Value&) {
        if (!c->fs.set_volume_label(root(), sarg(a, a.size() - 1))) return win32_error(c->fs.last_error(), kPermissionDenied);
        return hr::S_OK;
    };
    m[u"IsReady/2"] = [c, root](Args&, Value& out) {
        std::u16string name, fsname;
        u32 serial = 0;
        out = Value::boolean(c->fs.volume(root(), name, serial, fsname));
        return hr::S_OK;
    };
    o->bind("IDrive", m);
    return o;
}

// ---- FileSystemObject -------------------------------------------------------------------

ObjectRef file_system_object(CtxRef c) {
    auto o = std::make_shared<TableObject>(u"FileSystemObject");
    FsPort& fs = c->fs;
    ImplMap m;
    auto str = [](std::u16string (*fn)(const std::u16string&)) {
        return [fn](Args& a, Value& out) {
            out = Value::string(fn(sarg(a, 0)));
            return hr::S_OK;
        };
    };
    m[u"BuildPath/1"] = [](Args& a, Value& out) {
        out = Value::string(join(sarg(a, 0), sarg(a, 1)));
        return hr::S_OK;
    };
    m[u"GetDriveName/1"] = str(drive_of);
    m[u"GetParentFolderName/1"] = str(parent_of);
    m[u"GetFileName/1"] = str(file_name);
    m[u"GetBaseName/1"] = str(base_name);
    m[u"GetExtensionName/1"] = str(extension_name);
    m[u"GetAbsolutePathName/1"] = [&fs](Args& a, Value& out) {
        out = Value::string(fs.full_path(sarg(a, 0)));
        return hr::S_OK;
    };
    m[u"GetTempName/1"] = [](Args&, Value& out) {
        // "rad" + five hexadecimal digits + ".tmp".
        static std::mt19937 rng{std::random_device{}()};
        char buf[16];
        std::snprintf(buf, sizeof buf, "rad%05X.tmp", static_cast<unsigned>(rng() & 0xFFFFF));
        out = Value::string(vbscript::to_u16(buf));
        return hr::S_OK;
    };
    m[u"DriveExists/1"] = [&fs](Args& a, Value& out) {
        const std::u16string d = drive_of(sarg(a, 0).size() == 1 ? sarg(a, 0) + u":" : sarg(a, 0));
        bool found = false;
        for (const std::u16string& r : fs.logical_drives())
            found = found || (!d.empty() && vbscript::upper(r.substr(0, d.size())) == vbscript::upper(d));
        out = Value::boolean(found);
        return hr::S_OK;
    };
    m[u"FileExists/1"] = [&fs](Args& a, Value& out) {
        auto at = fs.attributes(sarg(a, 0));
        out = Value::boolean(at && (*at & kAttrDirectory) == 0);
        return hr::S_OK;
    };
    m[u"FolderExists/1"] = [&fs](Args& a, Value& out) {
        auto at = fs.attributes(sarg(a, 0));
        out = Value::boolean(at && (*at & kAttrDirectory) != 0);
        return hr::S_OK;
    };
    m[u"GetDrive/1"] = [c, &fs](Args& a, Value& out) {
        std::u16string s = sarg(a, 0);
        if (s.size() == 1) s += u":";
        const std::u16string d = drive_of(s);
        if (d.empty()) return ctl(kInvalidCall);
        bool found = d.size() > 2;
        for (const std::u16string& r : fs.logical_drives())
            found = found || vbscript::upper(r.substr(0, 2)) == vbscript::upper(d);
        if (!found) return ctl(kDeviceUnavailable);
        out = Value::object(make_drive(c, d));
        return hr::S_OK;
    };
    m[u"GetFile/1"] = [c, &fs](Args& a, Value& out) {
        const std::u16string p = fs.full_path(sarg(a, 0));
        auto at = fs.attributes(p);
        if (!at || (*at & kAttrDirectory) != 0) return ctl(kFileNotFound);
        out = Value::object(make_file(c, p));
        return hr::S_OK;
    };
    m[u"GetFolder/1"] = [c, &fs](Args& a, Value& out) {
        const std::u16string p = fs.full_path(sarg(a, 0));
        auto at = fs.attributes(p);
        if (!at || (*at & kAttrDirectory) == 0) return ctl(kPathNotFound);
        out = Value::object(make_folder(c, strip_trailing(p)));
        return hr::S_OK;
    };
    m[u"GetSpecialFolder/1"] = [c, &fs](Args& a, Value& out) {
        // SpecialFolderConst: WindowsFolder 0, SystemFolder 1, TemporaryFolder 2.
        const i32 which = iarg(a, 0);
        std::u16string p;
        if (which == 0) p = fs.windows_directory();
        else if (which == 1) p = fs.system_directory();
        else if (which == 2) p = fs.temp_directory();
        else return ctl(kInvalidCall);
        out = Value::object(make_folder(c, strip_trailing(p)));
        return hr::S_OK;
    };
    m[u"DeleteFile/1"] = [&fs](Args& a, Value&) {
        const bool force = barg(a, 1, false);
        const auto files = expand(fs, sarg(a, 0), false);
        if (files.empty()) return ctl(kFileNotFound);
        for (const std::u16string& p : files) {
            auto at = fs.attributes(p);
            if (at && (*at & kAttrReadOnly) != 0) {
                if (!force) return ctl(kPermissionDenied);
                (void)fs.set_attributes(p, kAttrNormal);
            }
            if (!fs.delete_file(p)) return win32_error(fs.last_error(), kPermissionDenied);
        }
        return hr::S_OK;
    };
    m[u"DeleteFolder/1"] = [&fs](Args& a, Value&) {
        const auto dirs = expand(fs, strip_trailing(sarg(a, 0)), true);
        if (dirs.empty()) return ctl(kPathNotFound);
        for (const std::u16string& p : dirs) {
            const HRESULT h = delete_tree(fs, p, barg(a, 1, false));
            if (hr::failed(h)) return h;
        }
        return hr::S_OK;
    };
    m[u"MoveFile/1"] = [&fs](Args& a, Value&) {
        const auto files = expand(fs, sarg(a, 0), false);
        if (files.empty()) return ctl(kFileNotFound);
        const std::u16string to = sarg(a, 1);
        for (const std::u16string& p : files) {
            const std::u16string d = (!to.empty() && sep(to.back())) || files.size() > 1 ? join(to, file_name(p)) : to;
            if (!fs.move_file(p, d)) return win32_error(fs.last_error(), kFileExists);
        }
        return hr::S_OK;
    };
    m[u"MoveFolder/1"] = [&fs](Args& a, Value&) {
        const auto dirs = expand(fs, strip_trailing(sarg(a, 0)), true);
        if (dirs.empty()) return ctl(kPathNotFound);
        const std::u16string to = sarg(a, 1);
        for (const std::u16string& p : dirs) {
            const std::u16string d = (!to.empty() && sep(to.back())) || dirs.size() > 1 ? join(to, file_name(p)) : to;
            if (!fs.move_file(p, d)) return win32_error(fs.last_error(), kFileExists);
        }
        return hr::S_OK;
    };
    m[u"CopyFile/1"] = [&fs](Args& a, Value&) {
        const auto files = expand(fs, sarg(a, 0), false);
        if (files.empty()) return ctl(kFileNotFound);
        const std::u16string to = sarg(a, 1);
        const bool overwrite = barg(a, 2, true);
        for (const std::u16string& p : files) {
            const std::u16string d = (!to.empty() && sep(to.back())) || files.size() > 1 ? join(to, file_name(p)) : to;
            if (!fs.copy_file(p, d, !overwrite)) return win32_error(fs.last_error(), kFileExists);
        }
        return hr::S_OK;
    };
    m[u"CopyFolder/1"] = [&fs](Args& a, Value&) {
        const auto dirs = expand(fs, strip_trailing(sarg(a, 0)), true);
        if (dirs.empty()) return ctl(kPathNotFound);
        const std::u16string to = sarg(a, 1);
        for (const std::u16string& p : dirs) {
            const std::u16string d = (!to.empty() && sep(to.back())) || dirs.size() > 1 ? join(to, file_name(p)) : to;
            const HRESULT h = copy_tree(fs, p, d, barg(a, 2, true));
            if (hr::failed(h)) return h;
        }
        return hr::S_OK;
    };
    m[u"CreateFolder/1"] = [c, &fs](Args& a, Value& out) {
        const std::u16string p = fs.full_path(sarg(a, 0));
        if (fs.attributes(p)) return ctl(kFileExists);
        if (!fs.create_directory(p)) return win32_error(fs.last_error());
        out = Value::object(make_folder(c, strip_trailing(p)));
        return hr::S_OK;
    };
    m[u"CreateTextFile/1"] = [c](Args& a, Value& out) {
        return open_stream(c, sarg(a, 0), kForWriting, true, barg(a, 2, false) ? -1 : 0, barg(a, 1, true), true, out);
    };
    m[u"OpenTextFile/1"] = [c](Args& a, Value& out) {
        return open_stream(c, sarg(a, 0), opt(a, 1) ? iarg(a, 1) : kForReading, barg(a, 2, false), opt(a, 3) ? iarg(a, 3) : 0,
                           false, false, out);
    };
    m[u"GetStandardStream/1"] = [c, &fs](Args& a, Value& out) {
        // StandardStreamTypes: StdIn 0, StdOut 1, StdErr 2.
        const i32 which = iarg(a, 0);
        if (which < 0 || which > 2) return ctl(kInvalidCall);
        const u64 h = fs.std_handle(which);
        if (h == 0) return win32_error(6, kBadFileName);
        out = Value::object(std::make_shared<TextStream>(c, h, which == 0 ? kForReading : kForWriting, barg(a, 1, false), false));
        return hr::S_OK;
    };
    m[u"GetFileVersion/1"] = [&fs](Args& a, Value& out) {
        out = Value::string(fs.file_version(sarg(a, 0)));
        return hr::S_OK;
    };
    m[u"Drives/2"] = [c, &fs](Args&, Value& out) {
        std::vector<std::pair<std::u16string, ObjectRef>> items;
        for (const std::u16string& r : fs.logical_drives()) {
            const std::u16string d = r.substr(0, 2);
            items.emplace_back(d, make_drive(c, d));
        }
        out = Value::object(make_collection("IDriveCollection", std::move(items)));
        return hr::S_OK;
    };
    o->bind("IFileSystem3", m);
    return o;
}

}  // namespace

ObjectRef make_dictionary() { return std::make_shared<Dictionary>(); }

ObjectRef make_file_system_object(FsPort& fs) { return file_system_object(std::make_shared<Ctx>(Ctx{fs})); }

}  // namespace vitreo::winapi::scrrun
