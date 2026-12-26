// SPDX-License-Identifier: LGPL-2.1-only
// A guest-implemented IMFByteStream over host bytes (the probe byte stream of
// tools/oracle_probe/mf_m5_source_probe.c, "== Resolver byte streams"):
// optional seekability, a failing GetLength, a cap on the bytes per read,
// BeginRead completing inline through the caller's IMFAsyncCallback, and the
// call log in the probe's notation ("caps pos len setpos(N) BR(pos,n) ER
// seek(o,off) eos close QI(<iid>)").
#pragma once

#include "mf_platform_fixture.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::mftest {

class FakeByteStreamFixture : public MfPlatformFixture {
protected:
    struct FakeStream {
        GuestAddr cell{0};
        std::vector<u8> data;
        bool seekable{true};
        bool length_fails{false};
        u32 max_read{0};  // 0: no cap
        /// An IMFAttributes the stream answers QI(IID_IMFAttributes) with
        /// (one reference added per QI; the fixture's table owns it); 0: none.
        GuestAddr attrs{0};
        u64 pos{0};
        bool closed{false};
        std::mutex mu;
        std::vector<std::string> log;
        u32 begin_reads{0};
        /// Runs inside BeginRead before the copy (a slow stream blocks here).
        std::function<void()> on_begin_read;
        std::string calls() {
            std::lock_guard<std::mutex> lock(mu);
            std::string s;
            for (const auto& l : log) s += (s.empty() ? "" : " ") + l;
            return s;
        }
    };

    static std::string iid_note(const MfGuid& g) {
        if (g == mfsrc::kIidIMFAttributes) return "IID_IMFAttributes";
        if (g == mfsrc::kIidIMFGetService) return "IID_IMFGetService";
        if (g == mfsrc::kIidIMFMediaEventGenerator) return "IID_IMFMediaEventGenerator";
        if (g == mfsrc::kIidIMFTrustedInput) return "IID_IMFTrustedInput";
        return "{unnamed}";
    }

    std::shared_ptr<FakeStream> make_fake_stream(std::vector<u8> bytes) {
        auto st = std::make_shared<FakeStream>();
        st->data = std::move(bytes);
        st->cell = make_fake();
        FakeGuestObject& f = fake(st->cell);
        const auto log = [st](std::string s) {
            std::lock_guard<std::mutex> lock(st->mu);
            st->log.push_back(std::move(s));
        };
        const auto arg64 = [this](const u64* a, usize i) -> u64 {
            return is64 ? a[i] : ((a[i] & 0xFFFFFFFFu) | (a[i + 1] << 32));
        };
        f.slots[0] = [this, st, log](Marshaler& m, const u64* a, usize) -> u32 {
            MfGuid iid{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), iid);
            if (iid == kIID_IUnknown || iid == mfsrc::kIidIMFByteStream) {
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), st->cell);
                std::lock_guard<std::mutex> lock(fake_mutex);
                ++fakes.at(st->cell).refs;
                return S_OK_HR;
            }
            if (iid == mfsrc::kIidIMFAttributes && st->attrs != 0) {
                log("QI(IID_IMFAttributes)=ok");
                (void)mgr.table().add_ref(st->attrs);
                (void)m.write_ptr(static_cast<GuestAddr>(a[2]), st->attrs);
                return S_OK_HR;
            }
            log("QI(" + iid_note(iid) + ")");
            (void)m.write_ptr(static_cast<GuestAddr>(a[2]), 0);
            return E_NOINTERFACE_HR;
        };
        f.slots[3] = [st, log](Marshaler& m, const u64* a, usize) -> u32 {  // GetCapabilities
            log("caps");
            const u32 caps = mfsrc::kByteStreamIsReadable | (st->seekable ? mfsrc::kByteStreamIsSeekable : 0u);
            return m.write_u32(static_cast<GuestAddr>(a[1]), caps).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[4] = [st, log](Marshaler& m, const u64* a, usize) -> u32 {  // GetLength
            log("len");
            if (st->length_fails) return 0x80004005u;
            return m.write_u64(static_cast<GuestAddr>(a[1]), st->data.size()).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[6] = [st, log](Marshaler& m, const u64* a, usize) -> u32 {  // GetCurrentPosition
            log("pos");
            std::lock_guard<std::mutex> lock(st->mu);
            return m.write_u64(static_cast<GuestAddr>(a[1]), st->pos).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[7] = [st, log, arg64](Marshaler&, const u64* a, usize) -> u32 {  // SetCurrentPosition
            const u64 p = arg64(a, 1);
            log("setpos(" + std::to_string(p) + ")");
            std::lock_guard<std::mutex> lock(st->mu);
            st->pos = p;
            return S_OK_HR;
        };
        f.slots[8] = [st, log](Marshaler& m, const u64* a, usize) -> u32 {  // IsEndOfStream
            log("eos");
            std::lock_guard<std::mutex> lock(st->mu);
            return m.write_u32(static_cast<GuestAddr>(a[1]), st->pos >= st->data.size() ? 1u : 0u).is_ok()
                       ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[10] = [this, st, log](Marshaler& m, const u64* a, usize) -> u32 {  // BeginRead(pb, cb, callback, state)
            const GuestAddr pb = static_cast<GuestAddr>(a[1]);
            u32 n = static_cast<u32>(a[2]);
            const GuestAddr callback = static_cast<GuestAddr>(a[3]), state = static_cast<GuestAddr>(a[4]);
            if (st->on_begin_read) st->on_begin_read();
            u32 got = 0;
            {
                std::lock_guard<std::mutex> lock(st->mu);
                st->log.push_back("BR(" + std::to_string(st->pos) + "," + std::to_string(n) + ")");
                ++st->begin_reads;
                if (st->max_read != 0) n = std::min(n, st->max_read);
                if (st->pos < st->data.size()) got = static_cast<u32>(std::min<u64>(n, st->data.size() - st->pos));
                if (got) EXPECT_TRUE(m.memory().write_bytes(pb, st->data.data() + st->pos, got).is_ok());
                st->pos += got;
            }
            // The read's IMFAsyncResult carries the byte count for EndRead.
            const GuestAddr res = mgr.async().new_result(m, st->cell, callback, state);
            if (res == 0) return E_OUTOFMEMORY_HR;
            {
                std::lock_guard<std::mutex> lock(st->mu);
                read_counts[res] = got;
            }
            const u64 inv[2] = {callback, res};
            (void)mgr.runtime().call(m, callback, 4, inv, 2);  // IMFAsyncCallback::Invoke
            (void)mgr.table().release(m, res);
            return S_OK_HR;
        };
        f.slots[11] = [st, log, this](Marshaler& m, const u64* a, usize) -> u32 {  // EndRead(result, pcbRead)
            log("ER");
            u32 got = 0;
            {
                std::lock_guard<std::mutex> lock(st->mu);
                auto it = read_counts.find(static_cast<GuestAddr>(a[1]));
                if (it == read_counts.end()) return E_INVALIDARG_HR;
                got = it->second;
                read_counts.erase(it);
            }
            return m.write_u32(static_cast<GuestAddr>(a[2]), got).is_ok() ? S_OK_HR : E_POINTER_HR;
        };
        f.slots[15] = [this, st, log, arg64](Marshaler& m, const u64* a, usize) -> u32 {  // Seek(origin, offset, flags, pcur)
            const u32 origin = static_cast<u32>(a[1]);
            const i64 off = static_cast<i64>(arg64(a, 2));
            const GuestAddr pcur = static_cast<GuestAddr>(a[is64 ? 4 : 5]);
            log("seek(" + std::to_string(origin) + "," + std::to_string(off) + ")");
            std::lock_guard<std::mutex> lock(st->mu);
            st->pos = origin == 0 ? static_cast<u64>(off) : st->pos + static_cast<u64>(off);
            if (pcur) (void)m.write_u64(pcur, st->pos);
            return S_OK_HR;
        };
        f.slots[17] = [st, log](Marshaler&, const u64*, usize) -> u32 {  // Close
            log("close");
            std::lock_guard<std::mutex> lock(st->mu);
            st->closed = true;
            return S_OK_HR;
        };
        return st;
    }

    std::map<GuestAddr, u32> read_counts;  // BeginRead result -> bytes read (under the stream's mutex)
};

}  // namespace vitreo::winapi::mftest
