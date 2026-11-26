// Superficies sin forma cerrada en surfaces.cpp: B-spline/NURBS, revolucion,
// extrusion lineal y offset. Se evaluan punto a punto y se invierten (punto 3D
// -> parametros (u,v)) de forma numerica, para recortarlas con el contorno de
// la cara igual que las analiticas.
#pragma once

#include <memory>
#include <vector>

#include "geom.h"
#include "nurbs.h"
#include "surfaces.h"

namespace stp {

// Curva generatriz de una superficie de barrido.
struct SweptCurve {
    enum class Kind { Line, Conic, Spline };
    Kind kind = Kind::Line;
    Vec3 origin;                // recta: origin + direction * t
    Vec3 direction{1, 0, 0};
    Frame frame;                // circulo/elipse: origen + x r1 cos t + y r2 sin t
    double r1 = 0.0, r2 = 0.0;
    NurbsCurve spline;

    Vec3 eval(double t) const;
};

class ParamSurface {
public:
    virtual ~ParamSurface() = default;

    // Dominio. Una direccion periodica (period > 0) se envuelve a
    // [lo, lo + period); una acotada se limita a [lo, hi]; si no es ninguna de
    // las dos, el parametro es libre (la recta de una extrusion).
    double uLo = 0.0, uHi = 1.0, vLo = 0.0, vHi = 1.0;
    bool uBounded = true, vBounded = true;
    double uPeriod = 0.0, vPeriod = 0.0;
    double hU = 1e-6, hV = 1e-6;  // paso de las derivadas numericas

    Vec3 point(double u, double v) const { return evalRaw(wrapU(u), wrapV(v)); }
    void derivatives(double u, double v, Vec3* su, Vec3* sv) const;
    // Punto y primeras derivadas juntos. Por defecto, diferencias centrales;
    // las NURBS las calculan exactas en una sola pasada.
    virtual void evalDerivs(double u, double v, Vec3* p, Vec3* su, Vec3* sv) const;
    // Normal unitaria Su x Sv; junto a un polo se toma un poco hacia dentro.
    Vec3 normal(double u, double v) const;
    // (u,v) del punto de la superficie mas cercano a p. hint, si lo hay, es el
    // (u,v) de un punto vecino: se parte de ahi y el resultado queda en su
    // mismo periodo. accept: distancia con la que basta el resultado del hint.
    virtual Vec2 invert(const Vec3& p, const Vec2* hint, double accept) const;

    // Valores de v en los que toda la linea de u es un solo punto (polo de la
    // esfera, vertice del cono, eje de un toro huso), y valores de u en los
    // que la linea de v lo es. Por defecto se miran los bordes acotados.
    virtual std::vector<double> uCollapseAt() const;
    virtual std::vector<double> vCollapseAt() const;

    double wrapU(double u) const;
    double wrapV(double v) const;
    double spanU() const { return uPeriod > 0 ? uPeriod : uHi - uLo; }
    double spanV() const { return vPeriod > 0 ? vPeriod : vHi - vLo; }
    bool finiteU() const { return uPeriod > 0 || uBounded; }
    bool finiteV() const { return vPeriod > 0 || vBounded; }

protected:
    virtual Vec3 evalRaw(double u, double v) const = 0;
    // Gauss-Newton desde uv; devuelve el (u,v) sin envolver y la distancia.
    Vec2 refine(const Vec3& p, Vec2 uv, double* dist) const;
    // Muestras para arrancar la inversion sin pista (solo dominios finitos).
    // Se calculan la primera vez que hacen falta.
    void useSeeds(int nu, int nv) {
        m_seedU = nu;
        m_seedV = nv;
    }
    const std::vector<Vec3>& seeds() const;
    mutable std::vector<Vec3> m_seeds;
    int m_seedU = 0, m_seedV = 0;
};

std::shared_ptr<ParamSurface> makeNurbsSurface(const NurbsSurface& surface);
std::shared_ptr<ParamSurface> makeRevolution(const SweptCurve& curve, const Vec3& axisOrigin,
                                             const Vec3& axisDir);
std::shared_ptr<ParamSurface> makeExtrusion(const SweptCurve& curve, const Vec3& direction);
std::shared_ptr<ParamSurface> makeOffset(std::shared_ptr<const ParamSurface> base, double distance);
std::shared_ptr<ParamSurface> makeAnalytic(const Surface& surface);

}  // namespace stp
