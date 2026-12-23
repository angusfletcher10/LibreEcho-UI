#pragma once

extern "C" {
#include "json.h"
}
#include <string.h>

namespace live {
// A non-owning view. Always navigate through the selected object and
// validate the entire array before looking at any decision or result.
struct Value {
    const char *s = nullptr;
    size_t n = 0;
    Value() = default;
    explicit Value(const char *body): s(body), n(body ? strlen(body) : 0) {}
    Value(const char *p, size_t length): s(p), n(length) {}
    explicit Value(json_span span): s(span.value), n(span.len) {}

    Value get(const char *key) const {
        json_member members[64];
        size_t count = 0;
        if (!s || json_object_members(s,n,members,64,&count)) return {};
        Value result;
        for (size_t i=0;i<count;++i) {
            const auto &m = members[i];
            // The wire protocols only have literal ASCII field names.
            if (memchr(m.name,'\\',m.name_len)) return {};
            if (strlen(key)!=m.name_len || memcmp(key,m.name,m.name_len)) continue;
            if (result.s) return {};
            result = Value(m.value,m.value_len);
        }
        return result;
    }
    template<size_t N> bool array(json_span (&items)[N], size_t &count) const {
        return s && !json_array_items(s,n,items,N,&count);
    }
    bool is(const char *literal) const {
        return s && n==strlen(literal)+2 && s[0]=='"' && s[n-1]=='"' &&
               !memcmp(s+1,literal,n-2);
    }
    template<size_t N> bool string(char (&out)[N]) const {
        return s && json_string_span(s,n,out,N)==1;
    }
    bool integer(int &out) const {
        if (!s || !n || n>11) return false;
        size_t i = s[0]=='-' ? 1 : 0;
        for (;i<n;++i) if (s[i]<'0' || s[i]>'9') return false;
        return json_int_span(s,n,&out)==1;
    }
    bool boolean(bool &out) const {
        int value;
        if (!s || json_bool_span(s,n,&value)!=1) return false;
        out = value!=0;
        return true;
    }
};
} // namespace live
