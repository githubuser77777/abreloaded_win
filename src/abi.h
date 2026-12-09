// AAPCS64 argument marshalling between guest registers and host C++ functions.
#pragma once

#include "cpu.h"

#include <tuple>
#include <type_traits>

namespace abr::abi {

// Walks arguments in AAPCS64 order (X0-X7, V0-V7, then stack slots of 8 bytes).
class ArgCursor {
public:
    explicit ArgCursor(cpu::Regs& r, int skip_gpr = 0, int skip_fpr = 0)
        : r_(r), ngrn_(skip_gpr), nsrn_(skip_fpr), sp_(r.sp()) {}
    u64 next_int() {
        if (ngrn_ < 8) return r_.x(ngrn_++);
        u64 v = *gptr<u64>(sp_ + nsaa_);
        nsaa_ += 8;
        return v;
    }
    double next_double() {
        if (nsrn_ < 8) return r_.d(nsrn_++);
        double v = *gptr<double>(sp_ + nsaa_);
        nsaa_ += 8;
        return v;
    }
    float next_float() {
        if (nsrn_ < 8) return r_.s(nsrn_++);
        float v = *gptr<float>(sp_ + nsaa_);
        nsaa_ += 8;
        return v;
    }
    int gprs_used() const { return ngrn_; }

private:
    cpu::Regs& r_;
    int ngrn_, nsrn_;
    u64 sp_;
    u64 nsaa_ = 0;
};

// Source of variadic arguments: either the remaining call arguments or a guest va_list.
class VarArgs {
public:
    virtual ~VarArgs() = default;
    virtual u64 next_int() = 0;
    virtual double next_double() = 0;
};

class RegVarArgs final : public VarArgs {
public:
    explicit RegVarArgs(ArgCursor& c) : c_(c) {}
    u64 next_int() override { return c_.next_int(); }
    double next_double() override { return c_.next_double(); }

private:
    ArgCursor& c_;
};

// AAPCS64 va_list (passed to v* functions as a pointer to this struct).
struct GuestVaList {
    u64 stack;
    u64 gr_top;
    u64 vr_top;
    s32 gr_offs;
    s32 vr_offs;
};

class GuestVaArgs final : public VarArgs {
public:
    explicit GuestVaArgs(u64 va_ptr) : v_(*gptr<GuestVaList>(va_ptr)) {}
    u64 next_int() override {
        if (v_.gr_offs < 0) {
            u64 val = *gptr<u64>(v_.gr_top + v_.gr_offs);
            v_.gr_offs += 8;
            return val;
        }
        u64 val = *gptr<u64>(v_.stack);
        v_.stack += 8;
        return val;
    }
    double next_double() override {
        if (v_.vr_offs < 0) {
            double val = *gptr<double>(v_.vr_top + v_.vr_offs);
            v_.vr_offs += 16;
            return val;
        }
        double val = *gptr<double>(v_.stack);
        v_.stack += 8;
        return val;
    }

private:
    GuestVaList v_;
};

// A jvalue-array style source (JNI Call*MethodA): 8-byte slots.
class ArrayVarArgs final : public VarArgs {
public:
    explicit ArrayVarArgs(u64 p) : p_(p) {}
    u64 next_int() override {
        u64 v = *gptr<u64>(p_);
        p_ += 8;
        return v;
    }
    double next_double() override {
        double v = *gptr<double>(p_);
        p_ += 8;
        return v;
    }

private:
    u64 p_;
};

template <typename T>
T get_arg(ArgCursor& c) {
    if constexpr (std::is_same_v<T, double>) return c.next_double();
    else if constexpr (std::is_same_v<T, float>) return c.next_float();
    else if constexpr (std::is_pointer_v<T>) return reinterpret_cast<T>(static_cast<uintptr_t>(c.next_int()));
    else if constexpr (std::is_same_v<T, bool>) return (c.next_int() & 0xff) != 0;
    else if constexpr (std::is_enum_v<T>) return static_cast<T>(c.next_int());
    else if constexpr (std::is_integral_v<T>) return static_cast<T>(c.next_int());
    else if constexpr (std::is_same_v<T, cpu::Regs*>) return nullptr;
    else static_assert(sizeof(T) == 0, "unsupported argument type");
}

template <typename R>
void set_ret(cpu::Regs& r, R v) {
    if constexpr (std::is_same_v<R, double>) r.set_d(0, v);
    else if constexpr (std::is_same_v<R, float>) r.set_s(0, v);
    else if constexpr (std::is_pointer_v<R>) r.set_x(0, static_cast<u64>(reinterpret_cast<uintptr_t>(v)));
    else if constexpr (std::is_same_v<R, bool>) r.set_x(0, v ? 1 : 0);
    else if constexpr (std::is_enum_v<R>) r.set_x(0, static_cast<u64>(v));
    else if constexpr (std::is_signed_v<R>) r.set_x(0, static_cast<u64>(static_cast<s64>(v)));
    else r.set_x(0, static_cast<u64>(v));
}

template <typename Sig>
struct Invoker;

template <typename R, typename... A>
struct Invoker<R (*)(A...)> {
    static void invoke(cpu::Regs& r, R (*fn)(A...)) {
        ArgCursor c(r);
        // Braced initialisation guarantees left-to-right evaluation.
        std::tuple<A...> args{get_arg<A>(c)...};
        if constexpr (std::is_void_v<R>) std::apply(fn, args);
        else set_ret<R>(r, std::apply(fn, args));
    }
};

// Static bridge: host function known at compile time.
template <auto Fn>
void bridge(cpu::Regs& r, void*) {
    Invoker<decltype(Fn)>::invoke(r, Fn);
}

// Dynamic bridge: host function pointer stored as SVC user data.
template <typename Sig>
void bridge_dyn(cpu::Regs& r, void* user) {
    Invoker<Sig>::invoke(r, reinterpret_cast<Sig>(user));
}

}  // namespace abr::abi
