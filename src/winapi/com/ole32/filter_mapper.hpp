#pragma once
/// @file filter_mapper.hpp
/// @brief DirectShow Filter Mapper (quartz.dll): CLSID_FilterMapper2 and
/// CLSID_FilterMapper both create one object exposing IFilterMapper (its own
/// identity) and IFilterMapper2 + IFilterMapper3 (one shared identity); the
/// IUnknown pointer is a third. Registration data lives in the capsule
/// registry the way Windows keeps it.
///
/// Contract: strmif.h, Learn "IFilterMapper", "IFilterMapper2",
/// "IFilterMapper3", "REGFILTER2", and the Windows 11 measurements in
/// tests/oracle_data/dshow_qi_census_probe*.expected and
/// tests/oracle_data/dshow_filter_mapper_probe*.expected.

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/thunk_registry.hpp"

namespace vitreo::winapi::inline ole32 {

/// True for CLSID_FilterMapper2 and CLSID_FilterMapper.
[[nodiscard]] bool filter_mapper_is_clsid(const Guid& clsid);

/// CoCreateInstance(CLSID_FilterMapper2 / CLSID_FilterMapper). @p claimed is
/// false for any other CLSID (the return value is then meaningless).
/// Supports aggregation (@p outer non-zero: @p iid must be IID_IUnknown).
[[nodiscard]] u32 filter_mapper_co_create_instance(ComCoreManager& mgr, Marshaler& m,
                                                   const Guid& clsid, const Guid& iid,
                                                   GuestAddr outer, GuestAddr ppv, bool& claimed);

/// Creates a filter mapper aggregated by @p outer_unknown (a guest IUnknown*,
/// must be non-zero) and returns in @p inner_unknown its non-delegating inner
/// IUnknown (guest pointer, one reference owned by the caller). The outer
/// object QIs the inner one for IFilterMapper / IFilterMapper2 /
/// IFilterMapper3; those interfaces' IUnknown methods delegate to
/// @p outer_unknown. The mapper never AddRefs @p outer_unknown.
/// Returns S_OK or E_OUTOFMEMORY / E_POINTER.
[[nodiscard]] u32 filter_mapper_create_aggregated(ComCoreManager& mgr, Marshaler& m,
                                                  GuestAddr outer_unknown, GuestAddr& inner_unknown);

/// Releases the reference filter_mapper_create_aggregated returned (calls the
/// inner IUnknown::Release; the object is destroyed when its count reaches 0).
void filter_mapper_release_inner(ComCoreManager& mgr, Marshaler& m, GuestAddr inner_unknown);

/// Interfaces with host method entry points (argument 0 is `this`), exported
/// through ole32's thunk table as Vitreo_FilterMapper_<Interface>_<slot>.
enum class FilterMapperInterface : u8 {
    InnerUnknown,
    IFilterMapper,
    IFilterMapper3, // also serves IFilterMapper2 (same vtable prefix)
    IEnumRegFilters,
    IEnumMoniker,
};

/// Method @p slot of @p iface (argument 0 is `this`): what the thunks call.
[[nodiscard]] u32 filter_mapper_method(ComCoreManager& mgr, Marshaler& m, FilterMapperInterface iface,
                                       u32 slot);

void append_filter_mapper_thunks(DllExports& exports, ComCoreManager& mgr);

} // namespace vitreo::winapi::ole32
