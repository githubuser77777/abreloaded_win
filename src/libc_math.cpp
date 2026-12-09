// libm: all functions use plain float/double, identical on both ABIs.
#include "bionic.h"

#include <cmath>

namespace abr {

namespace {

#define D1(n) double m_##n(double x) { return std::n(x); }
#define F1(n) float m_##n##f(float x) { return std::n(x); }
#define DF1(n) D1(n) F1(n)

DF1(acos) DF1(asin) DF1(atan) DF1(cos) DF1(sin) DF1(tan) DF1(cosh) DF1(sinh) DF1(tanh)
DF1(acosh) DF1(asinh) DF1(atanh) DF1(exp) DF1(exp2) DF1(log) DF1(log10) DF1(log2) DF1(logb)
DF1(cbrt) DF1(sqrt) DF1(nearbyint)

double m_atan2(double y, double x) { return std::atan2(y, x); }
float m_atan2f(float y, float x) { return std::atan2(y, x); }
double m_pow(double x, double y) { return std::pow(x, y); }
float m_powf(float x, float y) { return std::pow(x, y); }
double m_fmod(double x, double y) { return std::fmod(x, y); }
float m_fmodf(float x, float y) { return std::fmod(x, y); }
double m_hypot(double x, double y) { return std::hypot(x, y); }
float m_hypotf(float x, float y) { return std::hypot(x, y); }
double m_ldexp(double x, int e) { return std::ldexp(x, e); }
float m_ldexpf(float x, int e) { return std::ldexp(x, e); }
double m_scalbn(double x, int e) { return std::scalbn(x, e); }
double m_nextafter(double x, double y) { return std::nextafter(x, y); }
double m_modf(double x, u64 ip) { return std::modf(x, gptr<double>(ip)); }
float m_modff(float x, u64 ip) { return std::modf(x, gptr<float>(ip)); }
void m_sincos(double x, u64 s, u64 c) {
    *gptr<double>(s) = std::sin(x);
    *gptr<double>(c) = std::cos(x);
}
void m_sincosf(float x, u64 s, u64 c) {
    *gptr<float>(s) = std::sin(x);
    *gptr<float>(c) = std::cos(x);
}

}  // namespace

void register_libc_math() {
#define R1(n) ABR_REG(#n, m_##n); ABR_REG(#n "f", m_##n##f);
    R1(acos) R1(asin) R1(atan) R1(cos) R1(sin) R1(tan) R1(cosh) R1(sinh) R1(tanh)
    R1(acosh) R1(asinh) R1(atanh) R1(exp) R1(exp2) R1(log) R1(log10) R1(log2) R1(logb)
    R1(cbrt) R1(sqrt) R1(nearbyint) R1(atan2) R1(pow) R1(fmod) R1(hypot) R1(ldexp) R1(modf) R1(sincos)
#undef R1
    ABR_REG("scalbn", m_scalbn);
    ABR_REG("nextafter", m_nextafter);
}

}  // namespace abr
