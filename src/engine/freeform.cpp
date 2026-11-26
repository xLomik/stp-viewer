#include "freeform.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace stp {
namespace {

constexpr int kMaxDegree = 24;

double wrapPeriodic(double t, double lo, double period) {
    double r = std::fmod(t - lo, period);
    if (r < 0) r += period;
    return lo + r;
}

// El valor de t + k*period mas cercano a near.
double nearestPeriod(double t, double near, double period) {
    if (period <= 0) return t;
    return t + period * std::round((near - t) / period);
}

// Minimiza f(t) (distancia al cuadrado) con Newton numerico desde t; lo y hi
// acotan si bounded. Devuelve el t final y deja el valor en *value.
template <class F>
double newton1D(const F& f, double t, double h, bool bounded, double lo, double hi, double* value) {
    auto clampT = [&](double x) { return bounded ? std::max(lo, std::min(hi, x)) : x; };
    t = clampT(t);
    double ft = f(t);
    for (int it = 0; it < 40; ++it) {
        double ta = t - h, tb = t + h;
        if (bounded) {
            if (tb > hi) { tb = t; ta = t - 2 * h; }
            if (ta < lo) { ta = t; tb = t + 2 * h; }
        }
        const double fa = f(ta), fb = f(tb), fm = f((ta + tb) * 0.5);
        const double step = tb - ta;
        const double d1 = (fb - fa) / step;
        const double d2 = (fb - 2 * fm + fa) / (step * step * 0.25);
        double dt = d2 > 1e-300 ? -d1 / d2 : -d1;
        if (!std::isfinite(dt)) break;
        bool improved = false;
        for (int k = 0; k < 10; ++k) {
            const double nt = clampT(t + dt);
            const double nf = f(nt);
            if (nf < ft) {
                improved = std::fabs(nt - t) > h * 1e-3;
                t = nt;
                ft = nf;
                break;
            }
            dt *= 0.5;
        }
        if (!improved) break;
    }
    *value = ft;
    return t;
}

// Busca el minimo de f en [lo, hi] muestreando y afinando los mejores.
template <class F>
double minimize1D(const F& f, double lo, double hi, int samples, double h, bool bounded,
                  const double* hint, double accept, double* value) {
    double best = hint ? *hint : lo;
    double bestValue = std::numeric_limits<double>::infinity();
    if (hint) {
        best = newton1D(f, *hint, h, bounded, lo, hi, &bestValue);
        if (bestValue <= accept * accept) {
            *value = bestValue;
            return best;
        }
    }
    std::vector<std::pair<double, double>> scored;
    scored.reserve(samples + 1);
    for (int i = 0; i <= samples; ++i) {
        const double t = lo + (hi - lo) * i / samples;
        scored.emplace_back(f(t), t);
    }
    std::sort(scored.begin(), scored.end());
    for (std::size_t i = 0; i < scored.size() && i < 3; ++i) {
        double v = 0;
        const double t = newton1D(f, scored[i].second, h, bounded, lo, hi, &v);
        if (v < bestValue) {
            bestValue = v;
            best = t;
        }
    }
    *value = bestValue;
    return best;
}

// --- NURBS ------------------------------------------------------------------

int findSpan(const std::vector<double>& knots, int degree, int count, double t) {
    // Indice k con knots[k] <= t < knots[k+1], dentro de [degree, count-1].
    if (t >= knots[count]) return count - 1;
    if (t <= knots[degree]) return degree;
    const auto it = std::upper_bound(knots.begin() + degree, knots.begin() + count + 1, t);
    int k = static_cast<int>(it - knots.begin()) - 1;
    return std::max(degree, std::min(count - 1, k));
}

// Funciones base no nulas en t (The NURBS Book, A2.2).
void basisFunctions(const std::vector<double>& knots, int span, int degree, double t, double* N) {
    double left[kMaxDegree + 1], right[kMaxDegree + 1];
    N[0] = 1.0;
    for (int j = 1; j <= degree; ++j) {
        left[j] = t - knots[span + 1 - j];
        right[j] = knots[span + j] - t;
        double saved = 0.0;
        for (int r = 0; r < j; ++r) {
            const double den = right[r + 1] + left[j - r];
            const double temp = std::fabs(den) > 1e-300 ? N[r] / den : 0.0;
            N[r] = saved + right[r + 1] * temp;
            saved = left[j - r] * temp;
        }
        N[j] = saved;
    }
}

class NurbsPatch : public ParamSurface {
public:
    explicit NurbsPatch(const NurbsSurface& s)
        : m_s(s) {
        uLo = s.uMin();
        uHi = s.uMax();
        vLo = s.vMin();
        vHi = s.vMax();
        hU = std::max((uHi - uLo) * 1e-6, 1e-12);
        hV = std::max((vHi - vLo) * 1e-6, 1e-12);
        m_fast = s.degreeU <= kMaxDegree && s.degreeV <= kMaxDegree;
        m_hw.resize(s.controls.size() * 4);
        for (std::size_t i = 0; i < s.controls.size(); ++i) {
            const double w = s.weights.empty() ? 1.0 : s.weights[i];
            m_hw[4 * i + 0] = s.controls[i].x * w;
            m_hw[4 * i + 1] = s.controls[i].y * w;
            m_hw[4 * i + 2] = s.controls[i].z * w;
            m_hw[4 * i + 3] = w;
        }
        BBox box;
        for (const Vec3& c : s.controls) box.add(c);
        const double size = box.valid() ? std::max(box.diagonal(), 1e-9) : 1.0;

        // Cerrada en u: el borde u = uLo coincide con u = uHi en toda su
        // longitud (y no es un solo punto). Igual en v.
        auto closedU = [&]() {
            bool spread = false;
            for (int k = 0; k <= 6; ++k) {
                const double v = vLo + (vHi - vLo) * k / 6.0;
                const Vec3 a = evalRaw(uLo, v), b = evalRaw(uHi, v);
                if (distance(a, b) > size * 1e-7) return false;
                if (distance(a, evalRaw((uLo + uHi) * 0.5, v)) > size * 1e-6) spread = true;
            }
            return spread;
        };
        auto closedV = [&]() {
            bool spread = false;
            for (int k = 0; k <= 6; ++k) {
                const double u = uLo + (uHi - uLo) * k / 6.0;
                const Vec3 a = evalRaw(u, vLo), b = evalRaw(u, vHi);
                if (distance(a, b) > size * 1e-7) return false;
                if (distance(a, evalRaw(u, (vLo + vHi) * 0.5)) > size * 1e-6) spread = true;
            }
            return spread;
        };
        if (closedU()) uPeriod = uHi - uLo;
        if (closedV()) vPeriod = vHi - vLo;

        // Unas cuantas muestras por tramo de la B-spline.
        const int nu = std::max(6, std::min(32, 2 * (s.countU - s.degreeU) + 4));
        const int nv = std::max(6, std::min(32, 2 * (s.countV - s.degreeV) + 4));
        useSeeds(nu, nv);
    }

protected:
    Vec3 evalRaw(double u, double v) const override {
        if (!m_fast) return m_s.eval(u, v);
        const int pu = m_s.degreeU, pv = m_s.degreeV;
        const int su = findSpan(m_s.knotsU, pu, m_s.countU, u);
        const int sv = findSpan(m_s.knotsV, pv, m_s.countV, v);
        double Nu[kMaxDegree + 1], Nv[kMaxDegree + 1];
        basisFunctions(m_s.knotsU, su, pu, u, Nu);
        basisFunctions(m_s.knotsV, sv, pv, v, Nv);
        double x = 0, y = 0, z = 0, w = 0;
        for (int i = 0; i <= pu; ++i) {
            const std::size_t row = static_cast<std::size_t>(su - pu + i) * m_s.countV;
            double rx = 0, ry = 0, rz = 0, rw = 0;
            for (int j = 0; j <= pv; ++j) {
                const double* c = &m_hw[4 * (row + sv - pv + j)];
                rx += Nv[j] * c[0];
                ry += Nv[j] * c[1];
                rz += Nv[j] * c[2];
                rw += Nv[j] * c[3];
            }
            x += Nu[i] * rx;
            y += Nu[i] * ry;
            z += Nu[i] * rz;
            w += Nu[i] * rw;
        }
        if (std::fabs(w) < 1e-300) return Vec3(x, y, z);
        return Vec3(x / w, y / w, z / w);
    }

public:
    void evalDerivs(double u, double v, Vec3* p, Vec3* su, Vec3* sv) const override {
        if (!m_fast) {
            ParamSurface::evalDerivs(u, v, p, su, sv);
            return;
        }
        u = wrapU(u);
        v = wrapV(v);
        const int pu = m_s.degreeU, pv = m_s.degreeV;
        const int spU = findSpan(m_s.knotsU, pu, m_s.countU, u);
        const int spV = findSpan(m_s.knotsV, pv, m_s.countV, v);
        double Nu[kMaxDegree + 1], Nv[kMaxDegree + 1], dNu[kMaxDegree + 1], dNv[kMaxDegree + 1];
        basisWithDerivative(m_s.knotsU, spU, pu, u, Nu, dNu);
        basisWithDerivative(m_s.knotsV, spV, pv, v, Nv, dNv);
        // A = suma N w P, w = suma N w, y sus derivadas en u y en v.
        double A[4] = {0, 0, 0, 0}, Au[4] = {0, 0, 0, 0}, Av[4] = {0, 0, 0, 0};
        for (int i = 0; i <= pu; ++i) {
            const std::size_t row = static_cast<std::size_t>(spU - pu + i) * m_s.countV;
            double r[4] = {0, 0, 0, 0}, rv[4] = {0, 0, 0, 0};
            for (int j = 0; j <= pv; ++j) {
                const double* c = &m_hw[4 * (row + spV - pv + j)];
                for (int k = 0; k < 4; ++k) {
                    r[k] += Nv[j] * c[k];
                    rv[k] += dNv[j] * c[k];
                }
            }
            for (int k = 0; k < 4; ++k) {
                A[k] += Nu[i] * r[k];
                Au[k] += dNu[i] * r[k];
                Av[k] += Nu[i] * rv[k];
            }
        }
        const double w = std::fabs(A[3]) > 1e-300 ? A[3] : 1.0;
        const Vec3 S(A[0] / w, A[1] / w, A[2] / w);
        *p = S;
        *su = (Vec3(Au[0], Au[1], Au[2]) - S * Au[3]) * (1.0 / w);
        *sv = (Vec3(Av[0], Av[1], Av[2]) - S * Av[3]) * (1.0 / w);
    }

private:
    // Funciones base y sus primeras derivadas en t (The NURBS Book, A2.3).
    static void basisWithDerivative(const std::vector<double>& knots, int span, int degree, double t,
                                    double* N, double* dN) {
        basisFunctions(knots, span, degree, t, N);
        double lower[kMaxDegree + 1];
        basisFunctions(knots, span, degree - 1, t, lower);  // N_{span-p+1 .. span, p-1}
        for (int j = 0; j <= degree; ++j) {
            const int i = span - degree + j;
            double d = 0.0;
            if (j >= 1) {
                const double den = knots[i + degree] - knots[i];
                if (den > 1e-300) d += lower[j - 1] / den;
            }
            if (j <= degree - 1) {
                const double den = knots[i + degree + 1] - knots[i + 1];
                if (den > 1e-300) d -= lower[j] / den;
            }
            dN[j] = degree * d;
        }
    }

    NurbsSurface m_s;
    std::vector<double> m_hw;  // puntos de control homogeneos (x*w, y*w, z*w, w)
    bool m_fast = true;
};

// --- revolucion ---------------------------------------------------------------

void curveDomain(const SweptCurve& c, double* lo, double* hi, bool* bounded, double* period) {
    *bounded = false;
    *period = 0.0;
    *lo = -1.0;
    *hi = 1.0;
    switch (c.kind) {
        case SweptCurve::Kind::Spline:
            *lo = c.spline.tMin();
            *hi = c.spline.tMax();
            *bounded = true;
            break;
        case SweptCurve::Kind::Conic:
            *lo = -kPi;
            *hi = kPi;
            *period = 2 * kPi;
            break;
        case SweptCurve::Kind::Line:
            break;
    }
}

double curveStep(const SweptCurve& c, double lo, double hi) {
    if (c.kind == SweptCurve::Kind::Line) {
        const double len = length(c.direction);
        return len > 1e-300 ? 1e-6 / len : 1e-6;
    }
    return std::max((hi - lo) * 1e-6, 1e-12);
}

class Revolution : public ParamSurface {
public:
    Revolution(const SweptCurve& c, const Vec3& o, const Vec3& a)
        : m_c(c), m_o(o), m_a(normalize(a)) {
        uLo = 0.0;
        uHi = 2 * kPi;
        uPeriod = 2 * kPi;
        hU = 2 * kPi * 1e-6;
        bool bounded = false;
        double period = 0.0;
        curveDomain(c, &vLo, &vHi, &bounded, &period);
        vBounded = bounded;
        vPeriod = period;
        hV = curveStep(c, vLo, vHi);
    }

    Vec2 invert(const Vec3& p, const Vec2* hint, double accept) const override {
        const Vec3 d = p - m_o;
        const double zp = dot(d, m_a);
        const Vec3 radialP = d - m_a * zp;
        const double rp = length(radialP);

        auto meridian = [&](double t) {
            const Vec3 q = m_c.eval(t) - m_o;
            const double z = dot(q, m_a);
            const double r = length(q - m_a * z);
            return (r - rp) * (r - rp) + (z - zp) * (z - zp);
        };
        double value = 0;
        double v;
        const double* hv = hint ? &hint->y : nullptr;
        if (m_c.kind == SweptCurve::Kind::Line) {
            // Proyeccion en el plano meridiano sobre la cuerda t = 0..1.
            const Vec3 q0 = m_c.eval(0) - m_o, q1 = m_c.eval(1) - m_o;
            const double z0 = dot(q0, m_a), z1 = dot(q1, m_a);
            const double r0 = length(q0 - m_a * z0), r1 = length(q1 - m_a * z1);
            const double dr = r1 - r0, dz = z1 - z0;
            const double len2 = dr * dr + dz * dz;
            const double t0 = len2 > 1e-300 ? ((rp - r0) * dr + (zp - z0) * dz) / len2 : 0.0;
            v = newton1D(meridian, hv ? *hv : t0, hV, false, 0, 0, &value);
            if (hv) {
                double other = 0;
                const double alt = newton1D(meridian, t0, hV, false, 0, 0, &other);
                if (other < value) { v = alt; value = other; }
            }
        } else {
            v = minimize1D(meridian, vLo, vHi, 48, hV, vBounded, hv, accept, &value);
            if (vPeriod > 0 && hint) v = nearestPeriod(v, hint->y, vPeriod);
        }

        const Vec3 q = m_c.eval(wrapV(v)) - m_o;
        const Vec3 radialC = q - m_a * dot(q, m_a);
        double u = hint ? hint->x : 0.0;
        if (length(radialC) > 1e-12 && rp > 1e-12) {
            u = std::atan2(dot(cross(radialC, radialP), m_a), dot(radialC, radialP));
            if (hint) u = nearestPeriod(u, hint->x, uPeriod);
        }
        return Vec2(u, v);
    }

    std::vector<double> uCollapseAt() const override {
        std::vector<double> out = ParamSurface::uCollapseAt();
        if (m_c.kind == SweptCurve::Kind::Line) {
            // La recta corta el eje: ahi la superficie (un cono) tiene vertice.
            const Vec3 q0 = m_c.origin - m_o;
            const Vec3 r0 = q0 - m_a * dot(q0, m_a);
            const Vec3 rd = m_c.direction - m_a * dot(m_c.direction, m_a);
            const double dd = dot(rd, rd);
            if (dd > 1e-300) {
                const double t = -dot(r0, rd) / dd;
                if (length(r0 + rd * t) <= 1e-9 * std::max(1.0, length(q0))) out.push_back(t);
            }
        }
        return out;
    }

protected:
    Vec3 evalRaw(double u, double v) const override {
        const Vec3 q = m_c.eval(v) - m_o;
        const double z = dot(q, m_a);
        const Vec3 radial = q - m_a * z;
        const Vec3 side = cross(m_a, radial);
        return m_o + m_a * z + radial * std::cos(u) + side * std::sin(u);
    }

private:
    SweptCurve m_c;
    Vec3 m_o, m_a;
};

// --- extrusion ----------------------------------------------------------------

class Extrusion : public ParamSurface {
public:
    Extrusion(const SweptCurve& c, const Vec3& direction)
        : m_c(c), m_d(direction), m_dHat(normalize(direction)) {
        bool bounded = false;
        double period = 0.0;
        curveDomain(c, &uLo, &uHi, &bounded, &period);
        uBounded = bounded;
        uPeriod = period;
        hU = curveStep(c, uLo, uHi);
        vBounded = false;
        vLo = -1.0;
        vHi = 1.0;
        const double len = length(direction);
        hV = len > 1e-300 ? 1e-6 / len : 1e-6;
    }

    Vec2 invert(const Vec3& p, const Vec2* hint, double accept) const override {
        auto flat = [&](const Vec3& x) { return x - m_dHat * dot(x, m_dHat); };
        const Vec3 pf = flat(p);
        auto f = [&](double t) {
            const Vec3 e = flat(m_c.eval(t)) - pf;
            return dot(e, e);
        };
        double value = 0;
        double u;
        const double* hu = hint ? &hint->x : nullptr;
        if (m_c.kind == SweptCurve::Kind::Line) {
            const Vec3 o = flat(m_c.origin), l = flat(m_c.direction);
            const double len2 = dot(l, l);
            u = len2 > 1e-300 ? dot(pf - o, l) / len2 : 0.0;
        } else {
            u = minimize1D(f, uLo, uHi, 48, hU, uBounded, hu, accept, &value);
            if (uPeriod > 0 && hint) u = nearestPeriod(u, hint->x, uPeriod);
        }
        const double len2 = dot(m_d, m_d);
        const double v = len2 > 1e-300 ? dot(p - m_c.eval(wrapU(u)), m_d) / len2 : 0.0;
        return Vec2(u, v);
    }

protected:
    Vec3 evalRaw(double u, double v) const override { return m_c.eval(u) + m_d * v; }

private:
    SweptCurve m_c;
    Vec3 m_d, m_dHat;
};

// --- offset -------------------------------------------------------------------

class Offset : public ParamSurface {
public:
    Offset(std::shared_ptr<const ParamSurface> base, double distance)
        : m_base(std::move(base)), m_dist(distance) {
        uLo = m_base->uLo;
        uHi = m_base->uHi;
        vLo = m_base->vLo;
        vHi = m_base->vHi;
        uBounded = m_base->uBounded;
        vBounded = m_base->vBounded;
        uPeriod = m_base->uPeriod;
        vPeriod = m_base->vPeriod;
        hU = m_base->hU;
        hV = m_base->hV;
    }

    Vec2 invert(const Vec3& p, const Vec2* hint, double accept) const override {
        return m_base->invert(p, hint, accept + std::fabs(m_dist));
    }

protected:
    Vec3 evalRaw(double u, double v) const override {
        return m_base->point(u, v) + m_base->normal(u, v) * m_dist;
    }

private:
    std::shared_ptr<const ParamSurface> m_base;
    double m_dist;
};

// --- analiticas (base de un offset) ------------------------------------------

class Analytic : public ParamSurface {
public:
    explicit Analytic(const Surface& s) : m_s(s) {
        m_s.flipped = false;
        uBounded = vBounded = false;
        hU = hV = 1e-6;
        switch (s.type) {
            case Surface::Type::Cylinder:
            case Surface::Type::Cone:
                uLo = -kPi; uHi = kPi; uPeriod = 2 * kPi;
                break;
            case Surface::Type::Sphere:
                uLo = -kPi; uHi = kPi; uPeriod = 2 * kPi;
                vLo = -kPi * 0.5; vHi = kPi * 0.5; vBounded = true;
                break;
            case Surface::Type::Torus:
                uLo = vLo = -kPi; uHi = vHi = kPi; uPeriod = vPeriod = 2 * kPi;
                break;
            default:
                break;
        }
        if (uPeriod > 0) hU = 2 * kPi * 1e-6;
        if (vPeriod > 0 || vBounded) hV = 2 * kPi * 1e-6;
    }

    std::vector<double> uCollapseAt() const override {
        switch (m_s.type) {
            case Surface::Type::Sphere:
                return {-kPi * 0.5, kPi * 0.5};
            case Surface::Type::Cone: {
                const double slope = std::tan(m_s.halfAngle);
                if (std::fabs(slope) < 1e-12) return {};
                return {-m_s.radius / slope};
            }
            case Surface::Type::Torus:
                // Toro huso: el tubo cruza el eje donde R + r cos v = 0.
                if (m_s.minorRadius > m_s.radius && m_s.minorRadius > 0) {
                    const double v = std::acos(std::max(-1.0, std::min(1.0, -m_s.radius / m_s.minorRadius)));
                    return {-v, v};
                }
                return {};
            default:
                return {};
        }
    }

    Vec2 invert(const Vec3& p, const Vec2* hint, double) const override {
        if (m_s.type == Surface::Type::Torus && m_s.minorRadius > m_s.radius && hint) {
            // Toro huso: de las dos ramas, la que pasa por el punto; si las dos
            // (sobre el eje), la del lado del vecino.
            const Vec3 d = p - m_s.frame.origin;
            const double lx = dot(d, m_s.frame.x), ly = dot(d, m_s.frame.y), lz = dot(d, m_s.frame.z);
            const double rho = std::sqrt(lx * lx + ly * ly);
            Vec2 a(std::atan2(ly, lx), std::atan2(lz, rho - m_s.radius));
            Vec2 b(a.x + kPi, std::atan2(lz, -rho - m_s.radius));
            for (Vec2* t : {&a, &b}) {
                t->x = nearestPeriod(t->x, hint->x, uPeriod);
                t->y = nearestPeriod(t->y, hint->y, vPeriod);
            }
            const double ea = distance(m_s.eval(a.x, a.y), p);
            const double eb = distance(m_s.eval(b.x, b.y), p);
            const double tie = 1e-9 * (m_s.radius + m_s.minorRadius);
            if (std::fabs(ea - eb) > tie) return ea < eb ? a : b;
            const double da = std::hypot(a.x - hint->x, a.y - hint->y);
            const double db = std::hypot(b.x - hint->x, b.y - hint->y);
            return da <= db ? a : b;
        }
        Vec2 t = m_s.invert(p);
        if (hint) {
            t.x = nearestPeriod(t.x, hint->x, uPeriod);
            t.y = nearestPeriod(t.y, hint->y, vPeriod);
        }
        return t;
    }

protected:
    Vec3 evalRaw(double u, double v) const override { return m_s.eval(u, v); }

private:
    Surface m_s;
};

}  // namespace

Vec3 SweptCurve::eval(double t) const {
    switch (kind) {
        case Kind::Line: return origin + direction * t;
        case Kind::Conic:
            return frame.origin + frame.x * (r1 * std::cos(t)) + frame.y * (r2 * std::sin(t));
        case Kind::Spline: return spline.eval(t);
    }
    return origin;
}

double ParamSurface::wrapU(double u) const {
    if (uPeriod > 0) return wrapPeriodic(u, uLo, uPeriod);
    if (uBounded) return std::max(uLo, std::min(uHi, u));
    return u;
}

double ParamSurface::wrapV(double v) const {
    if (vPeriod > 0) return wrapPeriodic(v, vLo, vPeriod);
    if (vBounded) return std::max(vLo, std::min(vHi, v));
    return v;
}

void ParamSurface::derivatives(double u, double v, Vec3* su, Vec3* sv) const {
    Vec3 p;
    evalDerivs(u, v, &p, su, sv);
}

void ParamSurface::evalDerivs(double u, double v, Vec3* p, Vec3* su, Vec3* sv) const {
    *p = point(u, v);
    double ua = u - hU, ub = u + hU;
    if (uPeriod <= 0 && uBounded) {
        if (ub > uHi) { ub = u; ua = u - 2 * hU; }
        if (ua < uLo) { ua = u; ub = u + 2 * hU; }
    }
    double va = v - hV, vb = v + hV;
    if (vPeriod <= 0 && vBounded) {
        if (vb > vHi) { vb = v; va = v - 2 * hV; }
        if (va < vLo) { va = v; vb = v + 2 * hV; }
    }
    *su = (point(ub, v) - point(ua, v)) * (1.0 / (ub - ua));
    *sv = (point(u, vb) - point(u, va)) * (1.0 / (vb - va));
}

Vec3 ParamSurface::normal(double u, double v) const {
    const double cu = finiteU() ? uLo + spanU() * 0.5 : u;
    const double cv = finiteV() ? vLo + spanV() * 0.5 : v;
    const double steps[] = {0.0, 1e-4, 1e-3, 1e-2, 5e-2};
    for (double f : steps) {
        Vec3 su, sv;
        const double uu = u + (cu - u) * f;
        const double vv = v + (cv - v) * f;
        derivatives(uu, vv, &su, &sv);
        const Vec3 n = cross(su, sv);
        const double ln = length(n);
        if (ln > 1e-12 * length(su) * length(sv) && ln > 1e-300) return n * (1.0 / ln);
    }
    return Vec3(0, 0, 1);
}

namespace {

bool lineCollapses(const ParamSurface& s, bool alongU, double at) {
    Vec3 pts[5];
    for (int k = 0; k < 5; ++k) {
        const double t = alongU ? s.uLo + s.spanU() * k / 4.0 : s.vLo + s.spanV() * k / 4.0;
        pts[k] = alongU ? s.point(t, at) : s.point(at, t);
    }
    double spread = 0.0, size = 0.0;
    for (int k = 1; k < 5; ++k) spread = std::max(spread, distance(pts[0], pts[k]));
    const Vec3 a = s.point(s.uLo, s.vLo), b = s.point(s.uLo + s.spanU() * 0.5, s.vLo + s.spanV() * 0.5);
    const Vec3 c = s.point(s.uLo + s.spanU() * 0.999, s.vLo + s.spanV() * 0.999);
    size = std::max(distance(a, b), std::max(distance(b, c), distance(a, c)));
    return spread <= std::max(size, 1e-12) * 1e-7;
}

}  // namespace

std::vector<double> ParamSurface::uCollapseAt() const {
    std::vector<double> out;
    if (!finiteU() || !(vBounded && vPeriod <= 0)) return out;
    if (lineCollapses(*this, true, vLo)) out.push_back(vLo);
    if (lineCollapses(*this, true, vHi)) out.push_back(vHi);
    return out;
}

std::vector<double> ParamSurface::vCollapseAt() const {
    std::vector<double> out;
    if (!finiteV() || !(uBounded && uPeriod <= 0)) return out;
    if (lineCollapses(*this, false, uLo)) out.push_back(uLo);
    if (lineCollapses(*this, false, uHi)) out.push_back(uHi);
    return out;
}

Vec2 ParamSurface::refine(const Vec3& p, Vec2 uv, double* dist) const {
    auto clampUV = [&](Vec2 x) {
        if (uPeriod <= 0 && uBounded) x.x = std::max(uLo, std::min(uHi, x.x));
        if (vPeriod <= 0 && vBounded) x.y = std::max(vLo, std::min(vHi, x.y));
        return x;
    };
    uv = clampUV(uv);
    Vec3 r = point(uv.x, uv.y) - p;
    double d2 = dot(r, r);
    for (int it = 0; it < 40 && d2 > 0; ++it) {
        Vec3 su, sv, here;
        evalDerivs(uv.x, uv.y, &here, &su, &sv);
        const double a = dot(su, su), b = dot(su, sv), c = dot(sv, sv);
        const double g1 = dot(su, r), g2 = dot(sv, r);
        const double det = a * c - b * b;
        double du = 0, dv = 0;
        if (det > 1e-12 * a * c && a > 1e-300 && c > 1e-300) {
            du = (-g1 * c + g2 * b) / det;
            dv = (-g2 * a + g1 * b) / det;
        } else if (a >= c && a > 1e-300) {
            du = -g1 / a;
        } else if (c > 1e-300) {
            dv = -g2 / c;
        } else {
            break;
        }
        if (finiteU()) du = std::max(-spanU() * 0.25, std::min(spanU() * 0.25, du));
        if (finiteV()) dv = std::max(-spanV() * 0.25, std::min(spanV() * 0.25, dv));
        bool improved = false;
        for (int k = 0; k < 12; ++k) {
            const Vec2 next = clampUV(Vec2(uv.x + du, uv.y + dv));
            const Vec3 nr = point(next.x, next.y) - p;
            const double nd2 = dot(nr, nr);
            if (nd2 < d2) {
                const bool moved = std::fabs(next.x - uv.x) > hU * 1e-4 ||
                                   std::fabs(next.y - uv.y) > hV * 1e-4;
                uv = next;
                r = nr;
                d2 = nd2;
                improved = moved;
                break;
            }
            du *= 0.5;
            dv *= 0.5;
        }
        if (!improved) break;
    }
    *dist = std::sqrt(d2);
    return uv;
}

const std::vector<Vec3>& ParamSurface::seeds() const {
    if (m_seeds.empty() && m_seedU > 0 && m_seedV > 0) {
        m_seeds.reserve(static_cast<std::size_t>(m_seedU + 1) * (m_seedV + 1));
        for (int i = 0; i <= m_seedU; ++i) {
            for (int j = 0; j <= m_seedV; ++j) {
                m_seeds.push_back(point(uLo + spanU() * i / m_seedU, vLo + spanV() * j / m_seedV));
            }
        }
    }
    return m_seeds;
}

Vec2 ParamSurface::invert(const Vec3& p, const Vec2* hint, double accept) const {
    Vec2 best = hint ? *hint : Vec2(uLo + spanU() * 0.5, vLo + spanV() * 0.5);
    double bestDist = std::numeric_limits<double>::infinity();
    if (hint) {
        best = refine(p, *hint, &bestDist);
        if (bestDist <= accept) return best;
    }
    const std::vector<Vec3>& samples = seeds();
    if (samples.empty()) {
        if (!hint) best = refine(p, best, &bestDist);
        return best;
    }
    // Las tres muestras mas cercanas.
    int idx[3] = {-1, -1, -1};
    double dd[3] = {1e300, 1e300, 1e300};
    for (std::size_t s = 0; s < samples.size(); ++s) {
        const Vec3 e = samples[s] - p;
        const double d2 = dot(e, e);
        if (d2 >= dd[2]) continue;
        int k = 2;
        while (k > 0 && d2 < dd[k - 1]) {
            dd[k] = dd[k - 1];
            idx[k] = idx[k - 1];
            --k;
        }
        dd[k] = d2;
        idx[k] = static_cast<int>(s);
    }
    for (int k = 0; k < 3; ++k) {
        if (idx[k] < 0) continue;
        const int i = idx[k] / (m_seedV + 1);
        const int j = idx[k] % (m_seedV + 1);
        double d = 0;
        Vec2 uv = refine(p, Vec2(uLo + spanU() * i / m_seedU, vLo + spanV() * j / m_seedV), &d);
        if (d < bestDist - 1e-12 * (1 + d)) {
            if (hint) {
                uv.x = nearestPeriod(uv.x, hint->x, uPeriod);
                uv.y = nearestPeriod(uv.y, hint->y, vPeriod);
            }
            best = uv;
            bestDist = d;
        }
        if (bestDist <= accept) break;
    }
    return best;
}

std::shared_ptr<ParamSurface> makeNurbsSurface(const NurbsSurface& surface) {
    if (!surface.valid()) return nullptr;
    return std::make_shared<NurbsPatch>(surface);
}

std::shared_ptr<ParamSurface> makeRevolution(const SweptCurve& curve, const Vec3& axisOrigin,
                                             const Vec3& axisDir) {
    if (length(axisDir) < 1e-300) return nullptr;
    if (curve.kind == SweptCurve::Kind::Spline && !curve.spline.valid()) return nullptr;
    return std::make_shared<Revolution>(curve, axisOrigin, axisDir);
}

std::shared_ptr<ParamSurface> makeExtrusion(const SweptCurve& curve, const Vec3& direction) {
    if (length(direction) < 1e-300) return nullptr;
    if (curve.kind == SweptCurve::Kind::Spline && !curve.spline.valid()) return nullptr;
    return std::make_shared<Extrusion>(curve, direction);
}

std::shared_ptr<ParamSurface> makeOffset(std::shared_ptr<const ParamSurface> base, double distance) {
    if (!base) return nullptr;
    return std::make_shared<Offset>(std::move(base), distance);
}

std::shared_ptr<ParamSurface> makeAnalytic(const Surface& surface) {
    return std::make_shared<Analytic>(surface);
}

}  // namespace stp
