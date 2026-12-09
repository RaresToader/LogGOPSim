#pragma once

/*
 * goalx::format / print / println: the subset of std::format's syntax this code
 * uses, so that it builds with GCC 12 (Euler), which has neither <format> nor
 * <print>. Supported: "{}" and "{:spec}" with spec = [0][width][.precision][type],
 * type one of d x X f e g s c; "{{" and "}}". Arguments are used in order.
 * Floating-point "{}" gives the shortest round-trip form, like std::format.
 */

#include <charconv>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>

namespace goalx {

namespace detail {

struct FormatArg {
    enum Kind { SIGNED, UNSIGNED, FLOATING, STRING, CHAR, BOOL } kind;
    long long i = 0;
    unsigned long long u = 0;
    double d = 0;
    std::string_view s;
    char c = 0;
    bool b = false;
};

template <typename T>
FormatArg make_arg(const T& v) {
    using U = std::remove_cvref_t<T>;
    FormatArg a{};
    if constexpr (std::is_same_v<U, bool>) {
        a.kind = FormatArg::BOOL;
        a.b = v;
    } else if constexpr (std::is_same_v<U, char>) {
        a.kind = FormatArg::CHAR;
        a.c = v;
    } else if constexpr (std::is_integral_v<U> && std::is_signed_v<U>) {
        a.kind = FormatArg::SIGNED;
        a.i = static_cast<long long>(v);
    } else if constexpr (std::is_integral_v<U> || std::is_enum_v<U>) {
        a.kind = FormatArg::UNSIGNED;
        a.u = static_cast<unsigned long long>(v);
    } else if constexpr (std::is_floating_point_v<U>) {
        a.kind = FormatArg::FLOATING;
        a.d = static_cast<double>(v);
    } else if constexpr (std::is_convertible_v<const U&, std::string_view>) {
        a.kind = FormatArg::STRING;
        a.s = std::string_view(v);
    } else {
        static_assert(sizeof(U) == 0, "goalx::format: unsupported argument type");
    }
    return a;
}

inline void append_printf(std::string& out, const char* fmt, auto v) {
    char buf[128];
    const int n = std::snprintf(buf, sizeof buf, fmt, v);
    if (n > 0) out.append(buf, static_cast<std::size_t>(n) < sizeof buf ? n : sizeof buf - 1);
}

inline void pad(std::string& out, std::string_view s, int width, bool right) {
    const int fill = width > static_cast<int>(s.size()) ? width - static_cast<int>(s.size()) : 0;
    if (right) out.append(fill, ' ');
    out.append(s);
    if (!right) out.append(fill, ' ');
}

/* formats one argument according to spec (the text between ':' and '}', may be empty) */
inline void format_arg(std::string& out, std::string_view spec, const FormatArg& a) {
    bool zero = false;
    int width = 0, precision = -1;
    char type = 0;
    std::size_t p = 0;
    if (p < spec.size() && spec[p] == '0') {
        zero = true;
        p++;
    }
    while (p < spec.size() && spec[p] >= '0' && spec[p] <= '9') width = width * 10 + (spec[p++] - '0');
    if (p < spec.size() && spec[p] == '.') {
        precision = 0;
        p++;
        while (p < spec.size() && spec[p] >= '0' && spec[p] <= '9')
            precision = precision * 10 + (spec[p++] - '0');
    }
    if (p < spec.size()) type = spec[p];

    std::string conv = "%";
    if (zero) conv += '0';
    if (width > 0) conv += std::to_string(width);
    switch (a.kind) {
    case FormatArg::SIGNED:
    case FormatArg::UNSIGNED: {
        const bool hex = type == 'x' || type == 'X';
        if (type == 'c') {
            pad(out, std::string_view(reinterpret_cast<const char*>(&a.u), 1), width, false);
            return;
        }
        conv += "ll";
        conv += hex ? type : (a.kind == FormatArg::SIGNED ? 'd' : 'u');
        if (a.kind == FormatArg::SIGNED && !hex) append_printf(out, conv.c_str(), a.i);
        else append_printf(out, conv.c_str(), a.kind == FormatArg::SIGNED ? static_cast<unsigned long long>(a.i) : a.u);
        return;
    }
    case FormatArg::FLOATING: {
        if (type == 0 && precision < 0) { // shortest round trip, as std::format
            char buf[64];
            auto r = std::to_chars(buf, buf + sizeof buf, a.d);
            pad(out, std::string_view(buf, r.ptr - buf), width, true);
            return;
        }
        if (precision >= 0) conv += "." + std::to_string(precision);
        conv += type == 0 ? 'g' : type;
        append_printf(out, conv.c_str(), a.d);
        return;
    }
    case FormatArg::STRING: {
        std::string_view s = a.s;
        if (precision >= 0 && static_cast<std::size_t>(precision) < s.size()) s = s.substr(0, precision);
        pad(out, s, width, false);
        return;
    }
    case FormatArg::CHAR:
        pad(out, std::string_view(&a.c, 1), width, false);
        return;
    case FormatArg::BOOL:
        pad(out, a.b ? "true" : "false", width, false);
        return;
    }
}

inline std::string vformat(std::string_view fmt, const FormatArg* args, std::size_t nargs) {
    std::string out;
    out.reserve(fmt.size() + 16 * nargs);
    std::size_t next = 0;
    for (std::size_t i = 0; i < fmt.size(); i++) {
        const char ch = fmt[i];
        if (ch == '{') {
            if (i + 1 < fmt.size() && fmt[i + 1] == '{') {
                out += '{';
                i++;
                continue;
            }
            const std::size_t close = fmt.find('}', i);
            if (close == std::string_view::npos) {
                out.append(fmt.substr(i));
                break;
            }
            std::string_view field = fmt.substr(i + 1, close - i - 1);
            const std::size_t colon = field.find(':');
            const std::string_view spec = colon == std::string_view::npos ? "" : field.substr(colon + 1);
            if (next < nargs) format_arg(out, spec, args[next++]);
            else out += "{?}";
            i = close;
        } else if (ch == '}' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
            out += '}';
            i++;
        } else {
            out += ch;
        }
    }
    return out;
}

} // namespace detail

template <typename... Args>
std::string format(std::string_view fmt, const Args&... args) {
    const detail::FormatArg packed[] = {detail::make_arg(args)..., detail::FormatArg{}};
    return detail::vformat(fmt, packed, sizeof...(Args));
}

template <typename... Args>
void print(std::FILE* f, std::string_view fmt, const Args&... args) {
    const std::string s = format(fmt, args...);
    std::fwrite(s.data(), 1, s.size(), f);
}

template <typename... Args>
void println(std::FILE* f, std::string_view fmt, const Args&... args) {
    std::string s = format(fmt, args...);
    s += '\n';
    std::fwrite(s.data(), 1, s.size(), f);
}

template <typename... Args>
void print(std::string_view fmt, const Args&... args) {
    print(stdout, fmt, args...);
}

template <typename... Args>
void println(std::string_view fmt, const Args&... args) {
    println(stdout, fmt, args...);
}

template <typename... Args>
void print(std::ostream& os, std::string_view fmt, const Args&... args) {
    os << format(fmt, args...);
}

template <typename... Args>
void println(std::ostream& os, std::string_view fmt, const Args&... args) {
    os << format(fmt, args...) << '\n';
}

} // namespace goalx
