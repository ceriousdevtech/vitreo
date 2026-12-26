// SPDX-License-Identifier: LGPL-2.1-only
/// @file combase_application_data.cpp
/// @brief Windows.Storage.ApplicationData's activation factory and statics
///
/// Contract: windows.storage.idl (SDK 10.0.26100) for the interfaces, and
/// tools/oracle_probe/application_data_probe.c on Windows 11 from an
/// unpackaged process (x86 = x64): the factory is the COM identity (IUnknown,
/// IInspectable, IActivationFactory); IApplicationDataStatics and
/// IApplicationDataStatics2 are separate pointers; GetIids lists the three;
/// GetRuntimeClassName is E_ILLEGAL_METHOD_CALL; ActivateInstance E_NOTIMPL;
/// get_Current APPMODEL_ERROR_NO_PACKAGE with a NULL result, since a Vitreo
/// process has no package identity, and E_INVALIDARG for a NULL out pointer;
/// GetForUserAsync(NULL) E_INVALIDARG with a NULL operation.
///
/// Gaps: IMarshal (Windows answers it on every interface) is E_NOINTERFACE,
/// as for the other combase objects; IAgileObject returns the factory
/// pointer, where Windows hands out a separate one; GetForUserAsync with a
/// user was not measured and fails as get_Current does.

#include "winapi/com/combase/combase.hpp"
#include "winapi/com/combase/combase_internal.hpp"

namespace vitreo::winapi::inline combase {

bool CombaseManager::is_application_data(ObjectType type) {
    return type == ObjectType::ApplicationDataFactory || type == ObjectType::ApplicationDataStatics ||
           type == ObjectType::ApplicationDataStatics2;
}

GuestAddr CombaseManager::application_data_interface(GuestAddr factory, const vitreo::Guid& iid,
                                                     bool is_64bit) {
    auto it = m_objects.find(factory);
    if (it == m_objects.end() || it->second.type != ObjectType::ApplicationDataFactory) return 0;
    if (guid_equal(iid, kIID_IUnknown) || guid_equal(iid, IID_IINSPECTABLE) ||
        guid_equal(iid, IID_IACTIVATION_FACTORY) || guid_equal(iid, IID_IAGILEOBJECT)) {
        return factory;
    }
    usize index = 0;
    ObjectType type{};
    if (guid_equal(iid, IID_IAPPLICATION_DATA_STATICS)) {
        index = 0;
        type = ObjectType::ApplicationDataStatics;
    } else if (guid_equal(iid, IID_IAPPLICATION_DATA_STATICS2)) {
        index = 1;
        type = ObjectType::ApplicationDataStatics2;
    } else {
        return 0;
    }
    const GuestAddr existing = it->second.ui_views[index];
    if (existing != 0 && m_objects.contains(existing)) return existing;
    Object view{};
    view.type = type;
    view.ref_count = 0;  // counted on the factory
    view.ui_primary = factory;
    const GuestAddr address = allocate_object(std::move(view), is_64bit);
    if (address != 0) m_objects.at(factory).ui_views[index] = address;
    return address;
}

// HRESULT get_Current(ApplicationData** value)
void CombaseManager::impl_ApplicationDataGetCurrent(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    (void)m.write_ptr(out, 0);
    m.set_return(APPMODEL_ERROR_NO_PACKAGE);
}

// HRESULT GetForUserAsync(User* user, IAsyncOperation<ApplicationData*>** op)
void CombaseManager::impl_ApplicationDataGetForUserAsync(Marshaler& m) {
    const GuestAddr user = m.arg_ptr(1);
    const GuestAddr op = m.arg_ptr(2);
    if (op != 0) (void)m.write_ptr(op, 0);
    if (user == 0 || op == 0) {
        m.set_return(E_INVALIDARG);
        return;
    }
    m.set_return(APPMODEL_ERROR_NO_PACKAGE);
}

} // namespace vitreo::winapi::combase
