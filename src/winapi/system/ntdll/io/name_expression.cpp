/// @file name_expression.cpp
/// @brief File-name expression matching (see header).

#include "winapi/system/ntdll/io/name_expression.hpp"

#include "vitreo/case_fold.hpp"
#include <vitreo/common.hpp>

#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

class ExpressionMatcher {
public:
    ExpressionMatcher(std::u16string_view expression, std::u16string_view name)
        : m_expr(rtl_upcase(expression)), m_name(rtl_upcase(name)),
          m_memo((m_expr.size() + 1) * (m_name.size() + 1), -1) {
        m_last_dot = m_name.rfind(u'.');
    }

    [[nodiscard]] bool matches() { return at(0, 0); }

private:
    bool at(usize ei, usize ni) {
        signed char& slot = m_memo[ei * (m_name.size() + 1) + ni];
        if (slot < 0) slot = step(ei, ni) ? 1 : 0;
        return slot != 0;
    }

    bool step(usize ei, usize ni) {
        const usize n = m_name.size();
        if (ei == m_expr.size()) return ni == n;
        const char16_t c = m_expr[ei];
        const bool more = ni < n;
        switch (c) {
            case u'*': return at(ei + 1, ni) || (more && at(ei, ni + 1));
            case kDosStar: return at(ei + 1, ni) || (more && ni != m_last_dot && at(ei, ni + 1));
            case kDosQm: {
                if (more && m_name[ni] != u'.') return at(ei + 1, ni + 1);
                usize ej = ei;
                while (ej < m_expr.size() && m_expr[ej] == kDosQm) ++ej;
                return at(ej, ni);
            }
            case kDosDot:
                if (!more) return at(ei + 1, ni);
                return m_name[ni] == u'.' && at(ei + 1, ni + 1);
            case u'?': return more && at(ei + 1, ni + 1);
            default: return more && m_name[ni] == c && at(ei + 1, ni + 1);
        }
    }

    std::u16string m_expr;
    std::u16string m_name;
    std::vector<signed char> m_memo;
    usize m_last_dot = std::u16string::npos;
};

}  // namespace

bool is_name_in_expression(std::u16string_view expression, std::u16string_view name) {
    return ExpressionMatcher(expression, name).matches();
}

bool directory_entry_in_expression(std::u16string_view expression, std::u16string_view name) {
    if (is_name_in_expression(expression, name)) return true;
    return (name == u"." || name == u"..") && is_name_in_expression(expression, std::u16string_view());
}

std::u16string win32_to_nt_expression(std::u16string_view e) {
    if (e == u"*" || e == u"*.*") return u"*";
    std::u16string out;
    for (usize i = 0; i < e.size(); ++i) {
        const char16_t c = e[i];
        if (c == u'.') {
            if (i >= 1 && i + 1 == e.size() && e[i - 1] == u'*') {
                out.back() = kDosStar;
            } else if (i + 1 < e.size() && (e[i + 1] == u'?' || e[i + 1] == u'*')) {
                out.push_back(kDosDot);
            } else {
                out.push_back(u'.');
            }
        } else if (c == u'?') {
            out.push_back(kDosQm);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

}  // namespace vitreo::winapi::ntdll
