#include "step_model.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "budget.h"
#include "freeform.h"
#include "parallel.h"
#include "surfaces.h"
#include "tessellate.h"

namespace stp {
namespace {

constexpr int kMaxInstances = 20000;
constexpr int kMaxDepth = 32;

// El valor de t + k*period mas cercano a near.
double nearestPeriod(double t, double near, double period) {
    if (period <= 0) return t;
    return t + period * std::round((near - t) / period);
}

double normalizeAngle(double a) {
    while (a <= -kPi) a += 2 * kPi;
    while (a > kPi) a -= 2 * kPi;
    return a;
}

// --- B-spline / NURBS curve -------------------------------------------------

struct BSpline {
    int degree = 1;
    std::vector<Vec3> cps;
    std::vector<double> weights;
    std::vector<double> knots;

    bool valid() const {
        return degree >= 1 && cps.size() >= static_cast<std::size_t>(degree) + 1 &&
               knots.size() == cps.size() + degree + 1;
    }
    double tMin() const { return knots[degree]; }
    double tMax() const { return knots[knots.size() - degree - 1]; }

    Vec3 eval(double t) const {
        const int n = static_cast<int>(cps.size()) - 1;
        t = std::max(tMin(), std::min(tMax(), t));
        int k = degree;
        while (k < n && t >= knots[k + 1]) ++k;

        std::vector<Vec3> d(degree + 1);
        std::vector<double> w(degree + 1, 1.0);
        for (int j = 0; j <= degree; ++j) {
            const int idx = k - degree + j;
            const double wt = weights.empty() ? 1.0 : weights[idx];
            d[j] = cps[idx] * wt;
            w[j] = wt;
        }
        for (int r = 1; r <= degree; ++r) {
            for (int j = degree; j >= r; --j) {
                const int i = k - degree + j;
                const double den = knots[i + degree - r + 1] - knots[i];
                const double alpha = den > 1e-15 ? (t - knots[i]) / den : 0.0;
                d[j] = d[j - 1] * (1.0 - alpha) + d[j] * alpha;
                w[j] = w[j - 1] * (1.0 - alpha) + w[j] * alpha;
            }
        }
        return std::fabs(w[degree]) > 1e-15 ? d[degree] * (1.0 / w[degree]) : d[degree];
    }
};

struct BBox2 {
    Vec2 lo{1e300, 1e300};
    Vec2 hi{-1e300, -1e300};
    void add(const Vec2& p) {
        lo = Vec2(std::min(lo.x, p.x), std::min(lo.y, p.y));
        hi = Vec2(std::max(hi.x, p.x), std::max(hi.y, p.y));
    }
    Vec2 center() const { return Vec2((lo.x + hi.x) * 0.5, (lo.y + hi.y) * 0.5); }
};

void appendUnique(std::vector<Vec3>* out, const Vec3& p, double tol) {
    if (!out->empty() && distance(out->back(), p) <= tol) return;
    out->push_back(p);
}

}  // namespace

namespace {

// Lo que comparten el constructor principal y los que mallan una pieza
// repetida aparte (ver emitPlaced): superficies ya leidas y mallas locales.
struct SharedCaches {
    std::unordered_map<int, std::shared_ptr<const ParamSurface>> surfaces;
    std::unordered_map<int, std::shared_ptr<const Mesh>> groups;   // por grupo de representaciones
    std::unordered_map<int, std::shared_ptr<const Mesh>> mapped;   // por representacion de MAPPED_ITEM
};

class Builder {
public:
    Builder(const StepFile& file, Mesh* mesh, double quality, int budgetMs)
        : F(file), M(*mesh), m_quality(quality > 0 ? quality : 0.0015), m_budget(budgetMs),
          m_shared(std::make_shared<SharedCaches>()), m_threads(loadThreads()),
          m_parallelFaces(m_threads > 1), m_progress(currentLoadProgress()),
          m_facesDone(&m_facesDoneStorage) {}

    // Constructor para mallar una pieza en sus coordenadas locales con la
    // misma tolerancia y el mismo plazo que el principal. isolated: corre en
    // otro hilo, asi que no comparte las caches (no son seguras entre hilos).
    Builder(const Builder& parent, Mesh* mesh, bool isolated = false)
        : F(parent.F), M(*mesh), m_quality(parent.m_quality), m_modelSize(parent.m_modelSize),
          m_tol(parent.m_tol), m_weldTol(parent.m_weldTol), m_budget(parent.m_budget),
          m_shared(isolated ? std::make_shared<SharedCaches>() : parent.m_shared),
          m_localBox(parent.m_localBox), m_threads(parent.m_threads),
          m_parallelFaces(isolated ? false : parent.m_parallelFaces), m_progress(parent.m_progress),
          m_facesDone(parent.m_facesDone), m_facesTotal(parent.m_facesTotal) {}

    bool run(std::string* error, LoadStats* stats);

private:
    const StepFile& F;
    Mesh& M;
    double m_quality;
    double m_modelSize = 1.0;
    double m_tol = 0.01;
    double m_weldTol = 1e-7;

    Mat4 m_xf;
    std::unordered_map<int, std::vector<Vec3>> m_edgeCache;
    std::unordered_set<int> m_edgeEmitted;
    int m_instances = 0;
    Budget m_budget;
    bool m_truncated = false;
    std::shared_ptr<SharedCaches> m_shared;
    BBox m_localBox;

    // Carga en paralelo: piezas distintas en hilos distintos y, en una pieza
    // grande, sus caras. Las aristas de un cascaron se preparan antes en un solo
    // hilo (m_sharedEdges) para dibujarlas una vez.
    int m_threads = 1;
    bool m_parallelFaces = false;
    bool m_emitEdges = true;
    const std::unordered_map<int, std::vector<Vec3>>* m_sharedEdges = nullptr;
    LoadProgress* m_progress = nullptr;
    std::atomic<int> m_facesDoneStorage{0};
    std::atomic<int>* m_facesDone = nullptr;
    int m_facesTotal = 0;
    void faceDone();
    void emitLoopEdges(const Entity* loop, const Mat4& xf);

    // Se consulta una vez por cara y por instancia: basta para cortar a tiempo
    // sin encarecer los bucles internos.
    bool outOfTime() {
        if (m_truncated) return true;
        if (!m_budget.expired()) return false;
        m_truncated = true;
        return true;
    }

    const Entity* res(const Value& v) const { return F.get(v); }

    bool pointOf(const Value& v, Vec3* out) const;
    bool dirOf(const Value& v, Vec3* out) const;
    bool frameOf(const Value& v, Frame* out) const;
    bool vertexPoint(const Value& v, Vec3* out) const;
    static double numOf(const std::vector<Value>& p, std::size_t i, double fallback = 0.0) {
        return i < p.size() && p[i].isNum() ? p[i].num : fallback;
    }

    void estimateSize();
    void fitToAssembly(const std::vector<Mat4>& placements);
    void collectInstances();
    void emitGroup(const std::vector<int>& group, const Mat4& xf);
    void emitPlaced(const std::vector<int>& group, const Mat4& xf);
    void emitMapped(const Entity* rep, const Mat4& xf, int depth);
    void appendTransformed(const Mesh& local, const Mat4& xf);
    void emitRepresentation(const Entity* rep, const Mat4& xf, int depth);
    void emitItem(const Entity* item, const Mat4& xf, int depth);
    void buildShell(const Entity* shell, const Mat4& xf);
    void buildFace(const Entity* face, const Mat4& xf);
    void buildFaceTriangles(const Entity* face, const Mat4& xf, Surface* surface, bool* known);
    const Entity* basisCurve(const Entity* curve) const;
    void noteCircle(const Entity* edge, const Mat4& xf);
    void detectUnits();
    void emitCurveSet(const Entity* set, const Mat4& xf);

    bool loopPoints(const Entity* loop, std::vector<Vec3>* pts, const Mat4& xf);
    const std::vector<Vec3>* edgePoints(const Entity* edge);
    void sampleCurve(const Entity* curve, const Vec3& p0, const Vec3& p1, bool sameSense,
                     std::vector<Vec3>* out, int depth = 0);
    bool readBSpline(const Entity* curve, BSpline* out) const;
    void sampleBSpline(const BSpline& sp, const Vec3& p0, const Vec3& p1, std::vector<Vec3>* out);
    bool surfaceOf(const Entity* surf, Surface* out) const;
    void surfaceSteps(const Surface& surf, const std::vector<Vec2>& domain, double* uStep,
                      double* vStep) const;
    void addTessellated(const Surface& surf, const std::vector<std::vector<Vec3>>& loops,
                        const Mat4& xf);
    void addFullSurface(const Surface& surf, const Mat4& xf);
    void addPlanarFallback(const std::vector<std::vector<Vec3>>& loops, const Mat4& xf,
                           bool flipped);

    // Superficies libres (freeform.h).
    const Entity* basisSurface(const Entity* surf) const;
    bool readBSplineSurface(const Entity* surf, NurbsSurface* out) const;
    bool sweptCurveOf(const Entity* curve, SweptCurve* out) const;
    std::shared_ptr<const ParamSurface> paramSurfaceOf(const Entity* surf, int depth = 0);
    void paramSteps(const ParamSurface& surf, double u0, double u1, double v0, double v1,
                    double* uStep, double* vStep) const;
    bool addParametric(const ParamSurface& surf, const std::vector<std::vector<Vec3>>& loops,
                       const Mat4& xf, bool flipped);
};

bool Builder::pointOf(const Value& v, Vec3* out) const {
    const Entity* e = res(v);
    if (!e) return false;
    const std::vector<Value>* p = e->part("CARTESIAN_POINT");
    if (!p) p = e->part("POINT");
    if (!p || p->size() < 2) return false;
    const Value& coords = (*p)[1];
    if (!coords.isList() || coords.items.size() < 2) return false;
    out->x = coords.items[0].num;
    out->y = coords.items[1].num;
    out->z = coords.items.size() > 2 ? coords.items[2].num : 0.0;
    return true;
}

bool Builder::dirOf(const Value& v, Vec3* out) const {
    const Entity* e = res(v);
    if (!e) return false;
    const std::vector<Value>* p = e->part("DIRECTION");
    if (!p || p->size() < 2) return false;
    const Value& coords = (*p)[1];
    if (!coords.isList() || coords.items.size() < 2) return false;
    out->x = coords.items[0].num;
    out->y = coords.items[1].num;
    out->z = coords.items.size() > 2 ? coords.items[2].num : 0.0;
    return true;
}

bool Builder::frameOf(const Value& v, Frame* out) const {
    const Entity* e = res(v);
    if (!e) return false;
    const std::vector<Value>* p = e->part("AXIS2_PLACEMENT_3D");
    if (!p) p = e->part("AXIS2_PLACEMENT_2D");
    if (!p || p->size() < 2) return false;

    Vec3 origin;
    if (!pointOf((*p)[1], &origin)) return false;
    Vec3 axis(0, 0, 1);
    Vec3 refDir(1, 0, 0);
    if (p->size() > 2) dirOf((*p)[2], &axis);
    if (p->size() > 3) dirOf((*p)[3], &refDir);
    *out = makeFrame(origin, axis, refDir);
    return true;
}

bool Builder::vertexPoint(const Value& v, Vec3* out) const {
    const Entity* e = res(v);
    if (!e) return false;
    const std::vector<Value>* p = e->part("VERTEX_POINT");
    if (p && p->size() > 1) return pointOf((*p)[1], out);
    return pointOf(v, out);
}

// Tamano del modelo para la tolerancia de mallado. Se mide con los vertices de
// las aristas: los puntos de control de las B-spline y los origenes de los
// ejes pueden quedar muy lejos de la pieza (en linkrods.stp la caja de todos
// los CARTESIAN_POINT es 8 veces la de la pieza) y la malla saldria facetada.
void Builder::estimateSize() {
    BBox box;
    for (const auto& kv : F.entities()) {
        const std::vector<Value>* p = kv.second.part("VERTEX_POINT");
        Vec3 q;
        if (p && p->size() > 1 && pointOf((*p)[1], &q)) box.add(q);
    }
    if (!box.valid() || box.diagonal() <= 1e-9) {
        box = BBox();
        for (const auto& kv : F.entities()) {
            const std::vector<Value>* p = kv.second.part("CARTESIAN_POINT");
            if (!p || p->size() < 2) continue;
            const Value& c = (*p)[1];
            if (!c.isList() || c.items.size() < 3) continue;
            box.add(Vec3(c.items[0].num, c.items[1].num, c.items[2].num));
        }
    }
    m_modelSize = box.valid() ? box.diagonal() : 1.0;
    if (!(m_modelSize > 1e-9)) m_modelSize = 1.0;
    m_tol = m_modelSize * m_quality;
    m_weldTol = m_modelSize * 1e-7;
    m_localBox = box;
}

// En un ensamble la tolerancia de la pieza sola daria millones de triangulos
// (400 copias de una pieza de 95 mm en una placa de 2 m: 1,5 millones) y el
// dibujo por software se arrastra. Se usa la media geometrica entre el tamano
// de las piezas y el del ensamble colocado: mas gruesa cuanto mas grande el
// conjunto, sin llegar a la del conjunto entero. El limite de giro de la
// normal en cada celda mantiene redondas las piezas chicas.
void Builder::fitToAssembly(const std::vector<Mat4>& placements) {
    if (placements.size() < 2 || !m_localBox.valid()) return;
    BBox placed;
    const Vec3& lo = m_localBox.lo;
    const Vec3& hi = m_localBox.hi;
    for (const Mat4& xf : placements) {
        for (int c = 0; c < 8; ++c) {
            placed.add(xf.point(Vec3(c & 1 ? hi.x : lo.x, c & 2 ? hi.y : lo.y, c & 4 ? hi.z : lo.z)));
        }
    }
    if (!placed.valid() || placed.diagonal() <= m_modelSize) return;
    m_tol = std::sqrt(m_modelSize * placed.diagonal()) * m_quality;
}

// --- assembly structure -----------------------------------------------------

// Estructura del ensamble. Tres clases de enlace entre representaciones:
//  - REPRESENTATION_RELATIONSHIP_WITH_TRANSFORMATION: rep_1 es un componente
//    colocado dentro de rep_2 (arista dirigida, con matriz).
//  - (SHAPE_)REPRESENTATION_RELATIONSHIP sin transformacion: dos
//    representaciones de la misma pieza (Creo une asi la forma de la pieza con
//    su B-rep). No tiene direccion: se recorre en ambos sentidos.
//  - MAPPED_ITEM dentro de una representacion (lo resuelve emitItem).
// Las raices son las representaciones de los PRODUCT_DEFINITION que no son
// componente de nadie; asi no entran como raiz las representaciones de
// propiedades (PROPERTY_DEFINITION) ni las piezas que ya se colocan dentro de
// un ensamble. Sin estructura de producto se usa la regla anterior.
void Builder::collectInstances() {
    struct Link {
        int child = 0;
        Mat4 xf;
    };
    std::unordered_map<int, std::vector<Link>> children;
    std::unordered_map<int, std::vector<int>> sameShape;
    std::unordered_set<int> isChild;
    std::vector<int> repIds;

    for (const auto& kv : F.entities()) {
        const Entity& e = kv.second;
        if (e.type.find("SHAPE_REPRESENTATION") != std::string::npos ||
            e.type.find("SHAPE_MODEL") != std::string::npos) {
            if (e.params().size() >= 2 && e.params()[1].isList()) repIds.push_back(e.id);
        }
    }
    std::sort(repIds.begin(), repIds.end());

    for (const auto& kv : F.entities()) {
        const Entity& e = kv.second;
        const std::vector<Value>* rel = e.part("REPRESENTATION_RELATIONSHIP");
        if (!rel && e.parts.size() == 1 && e.is("SHAPE_REPRESENTATION_RELATIONSHIP")) rel = &e.params();
        if (!rel || rel->size() < 4) continue;
        const Value& r1 = (*rel)[2];
        const Value& r2 = (*rel)[3];
        if (!r1.isRef() || !r2.isRef() || r1.ref == r2.ref) continue;

        const std::vector<Value>* trans = e.part("REPRESENTATION_RELATIONSHIP_WITH_TRANSFORMATION");
        if (!trans || trans->empty()) {
            sameShape[r1.ref].push_back(r2.ref);
            sameShape[r2.ref].push_back(r1.ref);
            continue;
        }
        Mat4 xf;
        const Entity* op = res((*trans)[0]);
        if (op) {
            const std::vector<Value>* idt = op->part("ITEM_DEFINED_TRANSFORMATION");
            if (idt && idt->size() >= 4) {
                Frame from, to;
                const bool okFrom = frameOf((*idt)[2], &from);
                const bool okTo = frameOf((*idt)[3], &to);
                if (okFrom && okTo) {
                    xf = frameToMatrix(to) * inverseRigid(frameToMatrix(from));
                }
            }
        }
        // rep_1 is the component placed inside rep_2.
        children[r2.ref].push_back({r1.ref, xf});
        isChild.insert(r1.ref);
    }

    // Grupo de representaciones de una misma pieza (cierre por sameShape),
    // ordenado; el primero sirve de clave.
    std::unordered_map<int, std::vector<int>> groupCache;
    auto groupOf = [&](int rep) -> const std::vector<int>& {
        const auto hit = groupCache.find(rep);
        if (hit != groupCache.end()) return hit->second;
        std::vector<int> group{rep};
        std::unordered_set<int> seen{rep};
        for (std::size_t i = 0; i < group.size() && group.size() < 64; ++i) {
            const auto it = sameShape.find(group[i]);
            if (it == sameShape.end()) continue;
            for (int other : it->second) {
                if (seen.insert(other).second) group.push_back(other);
            }
        }
        std::sort(group.begin(), group.end());
        for (int member : group) groupCache[member] = group;
        return groupCache[rep];
    };

    // Raices segun la estructura de producto.
    std::unordered_set<int> componentDefs;
    for (const auto& kv : F.entities()) {
        const Entity& e = kv.second;
        const std::vector<Value>* use = e.part("NEXT_ASSEMBLY_USAGE_OCCURRENCE");
        if (!use) use = e.part("ASSEMBLY_COMPONENT_USAGE");
        if (use && use->size() > 4 && (*use)[4].isRef()) componentDefs.insert((*use)[4].ref);
    }
    std::vector<int> roots;
    for (const auto& kv : F.entities()) {
        const Entity& sdr = kv.second;
        if (!sdr.is("SHAPE_DEFINITION_REPRESENTATION") || sdr.params().size() < 2) continue;
        const Value& rep = sdr.params()[1];
        const Entity* pds = res(sdr.params()[0]);
        if (!rep.isRef() || !pds || !pds->is("PRODUCT_DEFINITION_SHAPE")) continue;
        const std::vector<Value>& pp = pds->params();
        const Entity* def = pp.size() > 2 ? res(pp[2]) : nullptr;
        // La forma de una colocacion (NAUO) o de un aspecto no es un producto.
        if (!def || def->type.compare(0, 18, "PRODUCT_DEFINITION") != 0) continue;
        if (componentDefs.count(def->id)) continue;
        roots.push_back(rep.ref);
    }

    if (roots.empty()) {
        // Sin productos: toda representacion que no este colocada en otra,
        // salvo las de propiedades y las que son otra forma de una pieza que
        // si esta colocada.
        std::unordered_set<int> propertyReps;
        for (const auto& kv : F.entities()) {
            const Entity& sdr = kv.second;
            if (!sdr.is("SHAPE_DEFINITION_REPRESENTATION") || sdr.params().size() < 2) continue;
            const Entity* def = res(sdr.params()[0]);
            if (def && def->is("PROPERTY_DEFINITION") && sdr.params()[1].isRef()) {
                propertyReps.insert(sdr.params()[1].ref);
            }
        }
        for (int id : repIds) {
            if (isChild.count(id) || propertyReps.count(id)) continue;
            bool placed = false;
            for (int member : groupOf(id)) placed = placed || isChild.count(member) > 0;
            if (!placed) roots.push_back(id);
        }
        if (roots.empty()) roots = repIds;
    }
    std::sort(roots.begin(), roots.end());

    // Recorrido: cada grupo colocado con su matriz.
    struct Pending {
        int rep;
        Mat4 xf;
        int depth;
    };
    std::vector<Pending> pending;
    std::unordered_set<int> rootGroups;
    for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
        // Dos representaciones de la misma pieza raiz se dibujan una vez.
        if (rootGroups.insert(groupOf(*it).front()).second) pending.push_back({*it, Mat4::identity(), 0});
    }
    // Primero las colocaciones; despues se malla, una vez por pieza repetida.
    std::vector<std::pair<int, Mat4>> placements;
    std::unordered_map<int, int> uses;
    int guard = 0;
    while (!pending.empty() && guard++ < kMaxInstances && !outOfTime()) {
        const Pending cur = pending.back();
        pending.pop_back();
        const std::vector<int> group = groupOf(cur.rep);
        placements.emplace_back(group.front(), cur.xf);
        ++uses[group.front()];
        if (cur.depth >= kMaxDepth) continue;
        for (auto member = group.rbegin(); member != group.rend(); ++member) {
            const auto it = children.find(*member);
            if (it == children.end()) continue;
            for (auto link = it->second.rbegin(); link != it->second.rend(); ++link) {
                pending.push_back({link->child, cur.xf * link->xf, cur.depth + 1});
            }
        }
    }
    {
        std::vector<Mat4> matrices;
        matrices.reserve(placements.size());
        for (const auto& placement : placements) matrices.push_back(placement.second);
        fitToAssembly(matrices);
    }
    // Piezas distintas en paralelo cuando hay bastantes para repartir; si son
    // pocas, cada una reparte sus caras (buildShell).
    std::vector<int> keys;
    std::unordered_map<int, std::size_t> keyIndex;
    for (const auto& placement : placements) {
        if (keyIndex.emplace(placement.first, keys.size()).second) keys.push_back(placement.first);
    }
    if (m_threads > 1 && keys.size() >= 2 * static_cast<std::size_t>(m_threads)) {
        std::vector<std::vector<int>> groups;
        groups.reserve(keys.size());
        for (int key : keys) groups.push_back(groupOf(key));
        std::vector<std::shared_ptr<Mesh>> locals(keys.size());
        std::vector<char> truncated(keys.size(), 0);
        parallelQueue(keys.size(), m_threads, [&](std::size_t i, int) {
            auto local = std::make_shared<Mesh>();
            Builder sub(*this, local.get(), true);
            sub.emitGroup(groups[i], Mat4::identity());
            truncated[i] = sub.m_truncated ? 1 : 0;
            locals[i] = std::move(local);
        });
        std::vector<int> remaining(keys.size(), 0);
        for (const auto& placement : placements) ++remaining[keyIndex[placement.first]];
        for (const auto& placement : placements) {
            const std::size_t i = keyIndex[placement.first];
            if (locals[i]) appendTransformed(*locals[i], placement.second);
            if (--remaining[i] == 0) locals[i].reset();  // libera la memoria cuanto antes
        }
        for (char t : truncated) {
            if (t) m_truncated = true;
        }
    } else {
        for (const auto& placement : placements) {
            if (outOfTime()) break;
            const std::vector<int>& group = groupOf(placement.first);
            if (uses[placement.first] > 1) {
                emitPlaced(group, placement.second);
            } else {
                emitGroup(group, placement.second);
            }
        }
    }

    if (M.empty()) {
        // No usable representation graph: fall back to every solid in the file.
        for (const auto& kv : F.entities()) {
            const Entity& e = kv.second;
            if (e.is("MANIFOLD_SOLID_BREP") || e.is("BREP_WITH_VOIDS") || e.is("FACETED_BREP") ||
                e.is("SHELL_BASED_SURFACE_MODEL")) {
                emitItem(&e, Mat4::identity(), 0);
            }
        }
    }
    if (M.empty()) {
        for (const Entity* shell : F.byType("CLOSED_SHELL")) emitItem(shell, Mat4::identity(), 0);
        for (const Entity* shell : F.byType("OPEN_SHELL")) emitItem(shell, Mat4::identity(), 0);
    }
}

// Los elementos de todas las representaciones de una pieza, cada uno una vez
// (la forma de la pieza y su B-rep suelen nombrar el mismo solido).
void Builder::emitGroup(const std::vector<int>& group, const Mat4& xf) {
    std::unordered_set<int> done;
    for (int id : group) {
        const Entity* rep = F.get(id);
        if (!rep || ++m_instances > kMaxInstances) continue;
        const std::vector<Value>& p = rep->params();
        if (p.size() < 2 || !p[1].isList()) continue;
        for (const Value& item : p[1].items) {
            if (item.isRef() && !done.insert(item.ref).second) continue;
            emitItem(res(item), xf, 0);
        }
    }
}

// Una pieza que aparece varias veces se malla una sola vez en sus coordenadas
// y cada copia es la misma malla movida con su matriz.
void Builder::emitPlaced(const std::vector<int>& group, const Mat4& xf) {
    const int key = group.front();
    auto it = m_shared->groups.find(key);
    if (it == m_shared->groups.end()) {
        auto local = std::make_shared<Mesh>();
        Builder sub(*this, local.get());
        sub.emitGroup(group, Mat4::identity());
        if (sub.m_truncated) m_truncated = true;
        it = m_shared->groups.emplace(key, std::move(local)).first;
    }
    appendTransformed(*it->second, xf);
}

void Builder::emitMapped(const Entity* rep, const Mat4& xf, int depth) {
    if (!rep || depth > kMaxDepth || ++m_instances > kMaxInstances) return;
    auto it = m_shared->mapped.find(rep->id);
    if (it == m_shared->mapped.end()) {
        auto local = std::make_shared<Mesh>();
        Builder sub(*this, local.get());
        sub.emitRepresentation(rep, Mat4::identity(), depth);
        if (sub.m_truncated) m_truncated = true;
        it = m_shared->mapped.emplace(rep->id, std::move(local)).first;
    }
    appendTransformed(*it->second, xf);
}

void Builder::appendTransformed(const Mesh& local, const Mat4& xf) {
    const std::uint32_t base = static_cast<std::uint32_t>(M.positions.size());
    const std::uint32_t firstTriangle = static_cast<std::uint32_t>(M.triangleCount());
    // Factor de escala de la matriz (las colocaciones son rigidas, pero un
    // MAPPED_ITEM puede escalar).
    const double scale = length(xf.direction(Vec3(1, 0, 0)));
    for (std::size_t i = 0; i < local.positions.size(); ++i) {
        M.addVertex(xf.point(local.positions[i]), normalize(xf.direction(local.normals[i])));
    }
    for (std::uint32_t index : local.indices) M.indices.push_back(base + index);
    for (std::size_t i = 0; i + 1 < local.edgeLines.size(); i += 2) {
        const bool curve = i / 2 < local.edgeCurve.size() && local.edgeCurve[i / 2] != 0;
        M.addSegment(xf.point(local.edgeLines[i]), xf.point(local.edgeLines[i + 1]), curve);
    }
    for (const FaceFeature& f : local.features.faces) {
        FaceFeature g = f;
        g.firstTriangle += firstTriangle;
        g.radius = f.radius * scale;
        g.axisOrigin = xf.point(f.axisOrigin);
        g.axisDir = normalize(xf.direction(f.axisDir));
        M.features.faces.push_back(g);
    }
    for (const CircleFeature& c : local.features.circles) {
        CircleFeature d = c;
        d.center = xf.point(c.center);
        d.normal = normalize(xf.direction(c.normal));
        d.xAxis = normalize(xf.direction(c.xAxis));
        d.radius = c.radius * scale;
        M.features.circles.push_back(d);
    }
    for (const ContourFeature& c : local.features.contours) {
        ContourFeature d = c;
        for (Vec3& q : d.points) q = xf.point(q);
        d.normal = normalize(xf.direction(c.normal));
        M.features.contours.push_back(d);
    }
    M.faces += local.faces;
    M.facesFailed += local.facesFailed;
    M.facesApproximated += local.facesApproximated;
    M.solids += local.solids;
}

void Builder::emitRepresentation(const Entity* rep, const Mat4& xf, int depth) {
    if (!rep || depth > kMaxDepth || ++m_instances > kMaxInstances) return;
    const std::vector<Value>& p = rep->params();
    if (p.size() < 2 || !p[1].isList()) return;
    for (const Value& item : p[1].items) {
        emitItem(res(item), xf, depth);
    }
}

void Builder::emitItem(const Entity* item, const Mat4& xf, int depth) {
    if (!item || depth > kMaxDepth || outOfTime()) return;

    if (item->is("MANIFOLD_SOLID_BREP") || item->is("FACETED_BREP") || item->is("BREP_WITH_VOIDS")) {
        const std::vector<Value>& p = item->params();
        if (p.size() > 1) {
            ++M.solids;
            buildShell(res(p[1]), xf);
        }
        if (item->is("BREP_WITH_VOIDS") && p.size() > 2 && p[2].isList()) {
            for (const Value& v : p[2].items) buildShell(res(v), xf);
        }
        return;
    }
    if (item->is("SHELL_BASED_SURFACE_MODEL") || item->is("FACE_BASED_SURFACE_MODEL")) {
        const std::vector<Value>& p = item->params();
        if (p.size() > 1 && p[1].isList()) {
            ++M.solids;
            for (const Value& v : p[1].items) buildShell(res(v), xf);
        }
        return;
    }
    if (item->is("CLOSED_SHELL") || item->is("OPEN_SHELL") || item->is("CONNECTED_FACE_SET")) {
        ++M.solids;
        buildShell(item, xf);
        return;
    }
    if (item->is("ADVANCED_FACE") || item->is("FACE_SURFACE")) {
        buildFace(item, xf);
        return;
    }
    if (item->is("MAPPED_ITEM")) {
        const std::vector<Value>& p = item->params();
        if (p.size() < 3) return;
        const Entity* map = res(p[1]);
        if (!map) return;
        const std::vector<Value>* rm = map->part("REPRESENTATION_MAP");
        if (!rm || rm->size() < 2) return;
        Frame origin, target;
        Mat4 local;
        if (frameOf((*rm)[0], &origin) && frameOf(p[2], &target)) {
            local = frameToMatrix(target) * inverseRigid(frameToMatrix(origin));
        }
        emitMapped(res((*rm)[1]), xf * local, depth + 1);
        return;
    }
    if (item->is("GEOMETRIC_CURVE_SET") || item->is("GEOMETRIC_SET")) {
        emitCurveSet(item, xf);
        return;
    }
}

void Builder::emitCurveSet(const Entity* set, const Mat4& xf) {
    const std::vector<Value>& p = set->params();
    if (p.size() < 2 || !p[1].isList()) return;
    for (const Value& v : p[1].items) {
        const Entity* c = res(v);
        if (!c) continue;
        std::vector<Vec3> pts;
        sampleCurve(c, Vec3(), Vec3(), true, &pts);
        const Entity* basis = basisCurve(c);
        const bool curved = basis && !basis->is("LINE") && !basis->is("POLYLINE");
        for (std::size_t i = 1; i < pts.size(); ++i) {
            M.addSegment(xf.point(pts[i - 1]), xf.point(pts[i]), curved);
        }
    }
}

void Builder::buildShell(const Entity* shell, const Mat4& xf) {
    // Las aristas se dibujan una vez por cascaron, no una vez por archivo: cada
    // copia de una pieza repetida necesita sus aristas y circulos para medir.
    m_edgeEmitted.clear();
    if (!shell) return;
    const std::vector<Value>& p = shell->params();
    if (p.size() < 2 || !p[1].isList()) return;
    std::vector<const Entity*> faces;
    faces.reserve(p[1].items.size());
    for (const Value& v : p[1].items) {
        if (const Entity* face = res(v)) faces.push_back(face);
    }

    if (m_parallelFaces && m_threads > 1 && faces.size() >= 64 && m_emitEdges) {
        // Pieza grande: primero todas sus aristas en este hilo (quedan en la
        // cache y se dibujan una vez), despues las caras repartidas en bloques
        // contiguos, que se unen en el mismo orden.
        for (const Entity* face : faces) {
            const std::vector<Value>& fp = face->params();
            if (fp.size() < 2 || !fp[1].isList()) continue;
            for (const Value& b : fp[1].items) {
                const Entity* bound = res(b);
                if (!bound || bound->params().size() < 2) continue;
                emitLoopEdges(res(bound->params()[1]), xf);
            }
        }
        // Cada hilo toma la siguiente cara libre (las caras cuestan muy distinto:
        // una placa con mil agujeros contra un cilindro) y la malla en su
        // propia malla; despues se unen en el orden del archivo.
        std::vector<Mesh> perFace(faces.size());
        std::vector<char> truncated(faces.size(), 0);
        parallelQueue(faces.size(), m_threads, [&](std::size_t i, int) {
            Builder sub(*this, &perFace[i], true);
            sub.m_emitEdges = false;
            sub.m_sharedEdges = &m_edgeCache;
            if (!sub.outOfTime()) sub.buildFace(faces[i], xf);
            truncated[i] = sub.m_truncated ? 1 : 0;
        });
        for (std::size_t i = 0; i < perFace.size(); ++i) {
            appendTransformed(perFace[i], Mat4::identity());
            perFace[i] = Mesh();  // libera la memoria de esa cara
            if (truncated[i]) m_truncated = true;
        }
        return;
    }

    for (const Entity* face : faces) {
        if (outOfTime()) return;
        buildFace(face, xf);
    }
}

// Las aristas de un contorno, como las dibuja loopPoints, sin mallar la cara.
void Builder::emitLoopEdges(const Entity* loop, const Mat4& xf) {
    if (!loop) return;
    if (loop->is("POLY_LOOP")) {
        std::vector<Vec3> pts;
        const std::vector<Value>& p = loop->params();
        if (p.size() < 2 || !p[1].isList()) return;
        for (const Value& v : p[1].items) {
            Vec3 q;
            if (pointOf(v, &q)) appendUnique(&pts, q, m_weldTol);
        }
        for (std::size_t i = 1; i < pts.size(); ++i) M.addSegment(xf.point(pts[i - 1]), xf.point(pts[i]));
        if (pts.size() > 2) M.addSegment(xf.point(pts.back()), xf.point(pts.front()));
        return;
    }
    if (!loop->is("EDGE_LOOP")) return;
    const std::vector<Value>& p = loop->params();
    if (p.size() < 2 || !p[1].isList()) return;
    for (const Value& v : p[1].items) {
        const Entity* oriented = res(v);
        if (!oriented || oriented->params().size() < 5) continue;
        const Entity* edge = res(oriented->params()[3]);
        if (!edge) continue;
        const std::vector<Vec3>* sampled = edgePoints(edge);
        if (!sampled || sampled->size() < 2) continue;
        if (!m_edgeEmitted.insert(edge->id).second) continue;
        const std::vector<Value>& ep = edge->params();
        const Entity* basis = ep.size() > 3 ? basisCurve(res(ep[3])) : nullptr;
        const bool curved = basis && !basis->is("LINE") && !basis->is("POLYLINE");
        for (std::size_t i = 1; i < sampled->size(); ++i) {
            M.addSegment(xf.point((*sampled)[i - 1]), xf.point((*sampled)[i]), curved);
        }
        noteCircle(edge, xf);
    }
}

void Builder::faceDone() {
    if (!m_facesDone) return;
    const int done = m_facesDone->fetch_add(1) + 1;
    if (m_progress && m_facesTotal > 0) {
        m_progress->report(300 + static_cast<int>(690.0 * std::min(done, m_facesTotal) / m_facesTotal));
    }
}

// --- curves -----------------------------------------------------------------

const std::vector<Vec3>* Builder::edgePoints(const Entity* edge) {
    if (m_sharedEdges) {
        // Solo lectura: el hilo dueno no la toca mientras corren los demas.
        const auto shared = m_sharedEdges->find(edge->id);
        if (shared != m_sharedEdges->end()) return &shared->second;
    }
    const auto cached = m_edgeCache.find(edge->id);
    if (cached != m_edgeCache.end()) return &cached->second;

    std::vector<Vec3> pts;
    const std::vector<Value>& p = edge->params();
    Vec3 p0, p1;
    const bool hasStart = p.size() > 1 && vertexPoint(p[1], &p0);
    const bool hasEnd = p.size() > 2 && vertexPoint(p[2], &p1);
    const bool sameSense = p.size() > 4 ? p[4].boolValue() : true;
    const Entity* curve = p.size() > 3 ? res(p[3]) : nullptr;

    if (curve && hasStart && hasEnd) {
        sampleCurve(curve, p0, p1, sameSense, &pts);
    } else if (hasStart && hasEnd) {
        pts.push_back(p0);
        pts.push_back(p1);
    }
    if (pts.size() < 2 && hasStart && hasEnd) {
        pts.clear();
        pts.push_back(p0);
        pts.push_back(p1);
    }
    return &m_edgeCache.emplace(edge->id, std::move(pts)).first->second;
}

// La curva geometrica que hay debajo de SURFACE_CURVE, SEAM_CURVE y compania.
const Entity* Builder::basisCurve(const Entity* curve) const {
    for (int depth = 0; curve && depth < 4; ++depth) {
        if (!curve->is("SURFACE_CURVE") && !curve->is("SEAM_CURVE") &&
            !curve->is("INTERSECTION_CURVE") && !curve->is("TRIMMED_CURVE")) {
            return curve;
        }
        const std::vector<Value>& p = curve->params();
        if (p.size() < 2) return nullptr;
        curve = res(p[1]);
    }
    return curve;
}

// Registra la arista como circulo exacto si su curva es CIRCLE. Los angulos se
// calculan igual que en sampleCurve para que el arco coincida con lo dibujado.
void Builder::noteCircle(const Entity* edge, const Mat4& xf) {
    const std::vector<Value>& p = edge->params();
    if (p.size() < 4) return;
    const Entity* curve = basisCurve(res(p[3]));
    if (!curve || !curve->is("CIRCLE")) return;
    const std::vector<Value>& cp = curve->params();
    Frame f;
    if (cp.size() < 3 || !frameOf(cp[1], &f)) return;
    const double radius = numOf(cp, 2, 0.0);
    if (radius <= 0) return;

    Vec3 p0, p1;
    const bool hasStart = p.size() > 1 && vertexPoint(p[1], &p0);
    const bool hasEnd = p.size() > 2 && vertexPoint(p[2], &p1);
    const bool sameSense = p.size() > 4 ? p[4].boolValue() : true;
    auto angleOf = [&](const Vec3& q) {
        const Vec3 d = q - f.origin;
        return std::atan2(dot(d, f.y), dot(d, f.x));
    };
    double start = 0.0, sweep = 2 * kPi;
    if (hasStart && hasEnd && distance(p0, p1) > std::max(m_weldTol, m_tol * 0.05)) {
        start = angleOf(p0);
        sweep = normalizeAngle(angleOf(p1) - start);
        if (sameSense && sweep <= 0) sweep += 2 * kPi;
        if (!sameSense && sweep >= 0) sweep -= 2 * kPi;
    } else if (hasStart) {
        start = angleOf(p0);
        if (!sameSense) sweep = -2 * kPi;
    }

    CircleFeature circle;
    circle.center = xf.point(f.origin);
    circle.xAxis = normalize(xf.direction(f.x));
    circle.normal = normalize(xf.direction(f.z));
    circle.radius = radius * length(xf.direction(f.x));
    circle.startAngle = start;
    circle.sweep = sweep;
    M.features.circles.push_back(circle);
}

// Unidad de longitud: el LENGTH_UNIT de menor numero (casi siempre hay uno solo).
void Builder::detectUnits() {
    int best = 0;
    for (const auto& entry : F.entities()) {
        const Entity& e = entry.second;
        if (!e.part("LENGTH_UNIT") || (best != 0 && e.id > best)) continue;
        LengthUnit unit = LengthUnit::Unknown;
        if (const std::vector<Value>* si = e.part("SI_UNIT")) {
            std::string prefix, name;
            for (const Value& v : *si) {
                if (v.kind != Value::Kind::Enum) continue;
                if (v.text == "METRE") name = v.text;
                else prefix = v.text;
            }
            if (name != "METRE") continue;
            if (prefix == "MILLI") unit = LengthUnit::Millimeter;
            else if (prefix == "CENTI") unit = LengthUnit::Centimeter;
            else if (prefix.empty()) unit = LengthUnit::Meter;
        } else if (const std::vector<Value>* conversion = e.part("CONVERSION_BASED_UNIT")) {
            if (conversion->empty() || (*conversion)[0].kind != Value::Kind::String) continue;
            std::string name = (*conversion)[0].text;
            for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (name == "INCH") unit = LengthUnit::Inch;
            else if (name == "FOOT") unit = LengthUnit::Foot;
            else if (name == "MILLIMETRE" || name == "MILLIMETER") unit = LengthUnit::Millimeter;
        } else {
            continue;
        }
        best = e.id;
        M.units = unit;
    }
}

bool Builder::readBSpline(const Entity* curve, BSpline* out) const {
    // Entidad simple: B_SPLINE_CURVE_WITH_KNOTS('nombre', grado, puntos, ...,
    // multiplicidades, nudos, ...). Compleja: cada parte sin el nombre, que va
    // en REPRESENTATION_ITEM; el grado y los puntos en B_SPLINE_CURVE, los
    // nudos en B_SPLINE_CURVE_WITH_KNOTS y los pesos en RATIONAL_B_SPLINE_CURVE.
    const std::vector<Value>* base = curve->part("B_SPLINE_CURVE_WITH_KNOTS");
    const std::vector<Value>* common = curve->part("B_SPLINE_CURVE");
    if (!common) common = base;
    if (!common) common = curve->part("BEZIER_CURVE");
    if (!common) common = curve->part("UNIFORM_CURVE");
    if (!common) common = curve->part("QUASI_UNIFORM_CURVE");
    if (!common || common->empty()) return false;
    const std::size_t off = (*common)[0].kind == Value::Kind::String ? 1 : 0;
    if (common->size() < off + 2) return false;

    out->degree = static_cast<int>(numOf(*common, off, 1));
    const Value& cpList = (*common)[off + 1];
    if (!cpList.isList()) return false;
    for (const Value& v : cpList.items) {
        Vec3 p;
        if (!pointOf(v, &p)) return false;
        out->cps.push_back(p);
    }
    if (out->degree < 1 || out->cps.size() < static_cast<std::size_t>(out->degree) + 1) return false;

    const std::vector<Value>* rational = curve->part("RATIONAL_B_SPLINE_CURVE");
    if (rational && !rational->empty() && rational->back().isList()) {
        for (const Value& v : rational->back().items) out->weights.push_back(v.num);
        if (out->weights.size() != out->cps.size()) out->weights.clear();
    }

    if (base) {
        const std::size_t k = base == common ? off + 5 : 0;
        if (base->size() > k + 1) {
            const Value& mult = (*base)[k];
            const Value& knots = (*base)[k + 1];
            if (mult.isList() && knots.isList() && mult.items.size() == knots.items.size()) {
                for (std::size_t i = 0; i < knots.items.size(); ++i) {
                    const int count = static_cast<int>(mult.items[i].num);
                    for (int c = 0; c < count; ++c) out->knots.push_back(knots.items[i].num);
                }
            }
        }
    }
    if (out->knots.size() != out->cps.size() + out->degree + 1) {
        // Uniform/Bezier variants: synthesize a clamped knot vector.
        out->knots.clear();
        const int n = static_cast<int>(out->cps.size());
        const int d = out->degree;
        for (int i = 0; i <= d; ++i) out->knots.push_back(0.0);
        for (int i = 1; i < n - d; ++i) out->knots.push_back(static_cast<double>(i) / (n - d));
        for (int i = 0; i <= d; ++i) out->knots.push_back(1.0);
    }
    return out->valid();
}

void Builder::sampleBSpline(const BSpline& sp, const Vec3& p0, const Vec3& p1,
                            std::vector<Vec3>* out) {
    const double t0 = sp.tMin();
    const double t1 = sp.tMax();
    const int coarse = 64;
    std::vector<Vec3> dense;
    dense.reserve(coarse + 1);
    for (int i = 0; i <= coarse; ++i) {
        dense.push_back(sp.eval(t0 + (t1 - t0) * i / coarse));
    }

    // Trim to the edge's own endpoints when the curve extends past them.
    double best0 = 0.0, best1 = 1.0;
    if (distance(p0, p1) > m_weldTol || distance(dense.front(), p0) > m_tol) {
        double d0 = 1e300, d1 = 1e300;
        for (int i = 0; i <= coarse; ++i) {
            const double f = static_cast<double>(i) / coarse;
            const double a = distance(dense[i], p0);
            const double b = distance(dense[i], p1);
            if (a < d0) { d0 = a; best0 = f; }
            if (b < d1) { d1 = b; best1 = f; }
        }
        if (d0 > m_modelSize * 0.02 || d1 > m_modelSize * 0.02) { best0 = 0.0; best1 = 1.0; }
    }
    if (std::fabs(best1 - best0) < 1e-9) { best0 = 0.0; best1 = 1.0; }

    const double span = std::fabs(best1 - best0) * (t1 - t0);
    int steps = 2;
    {
        double len = 0.0;
        for (int i = 1; i <= coarse; ++i) len += distance(dense[i - 1], dense[i]);
        len *= std::fabs(best1 - best0);
        steps = static_cast<int>(std::ceil(std::sqrt(std::max(1.0, len / std::max(m_tol, 1e-9)))) * 2);
        steps = std::max(6, std::min(240, steps));
    }
    (void)span;

    for (int i = 0; i <= steps; ++i) {
        const double f = best0 + (best1 - best0) * i / steps;
        appendUnique(out, sp.eval(t0 + (t1 - t0) * f), m_weldTol);
    }
    if (!out->empty()) {
        if (distance(out->front(), p0) < m_tol * 4) out->front() = p0;
        if (distance(out->back(), p1) < m_tol * 4) out->back() = p1;
    }
}

void Builder::sampleCurve(const Entity* curve, const Vec3& p0, const Vec3& p1, bool sameSense,
                          std::vector<Vec3>* out, int depth) {
    if (!curve || depth > 8) {
        appendUnique(out, p0, m_weldTol);
        appendUnique(out, p1, m_weldTol);
        return;
    }

    if (curve->is("LINE")) {
        appendUnique(out, p0, m_weldTol);
        appendUnique(out, p1, m_weldTol);
        return;
    }

    if (curve->is("CIRCLE") || curve->is("ELLIPSE")) {
        const std::vector<Value>& p = curve->params();
        Frame f;
        if (!frameOf(p[1], &f)) {
            appendUnique(out, p0, m_weldTol);
            appendUnique(out, p1, m_weldTol);
            return;
        }
        const bool ellipse = curve->is("ELLIPSE");
        const double r1 = numOf(p, 2, 1.0);
        const double r2 = ellipse ? numOf(p, 3, r1) : r1;

        auto angleOf = [&](const Vec3& q) {
            const Vec3 d = q - f.origin;
            return std::atan2(dot(d, f.y) / std::max(r2, 1e-12), dot(d, f.x) / std::max(r1, 1e-12));
        };
        const bool closed = distance(p0, p1) <= std::max(m_weldTol, m_tol * 0.05);
        double a0 = angleOf(p0);
        double a1 = angleOf(p1);
        double sweep;
        if (closed) {
            sweep = sameSense ? 2 * kPi : -2 * kPi;
        } else {
            sweep = normalizeAngle(a1 - a0);
            if (sameSense && sweep <= 0) sweep += 2 * kPi;
            if (!sameSense && sweep >= 0) sweep -= 2 * kPi;
        }

        const double rMax = std::max(r1, r2);
        double step = kPi / 12.0;
        if (rMax > 1e-12) {
            const double ratio = std::max(0.0, 1.0 - m_tol / rMax);
            step = 2.0 * std::acos(std::min(1.0, ratio));
            step = std::max(2 * kPi / 180.0, std::min(kPi / 6.0, step));
        }
        int steps = static_cast<int>(std::ceil(std::fabs(sweep) / step));
        steps = std::max(2, std::min(360, steps));

        for (int i = 0; i <= steps; ++i) {
            const double a = a0 + sweep * i / steps;
            const Vec3 q = f.origin + f.x * (r1 * std::cos(a)) + f.y * (r2 * std::sin(a));
            appendUnique(out, q, m_weldTol);
        }
        if (!out->empty() && !closed) {
            out->front() = p0;
            out->back() = p1;
        }
        return;
    }

    if (curve->is("POLYLINE")) {
        const std::vector<Value>& p = curve->params();
        if (p.size() > 1 && p[1].isList()) {
            for (const Value& v : p[1].items) {
                Vec3 q;
                if (pointOf(v, &q)) appendUnique(out, q, m_weldTol);
            }
        }
        if (!sameSense) std::reverse(out->begin(), out->end());
        return;
    }

    if (curve->is("TRIMMED_CURVE")) {
        const std::vector<Value>& p = curve->params();
        const Entity* basis = p.size() > 1 ? res(p[1]) : nullptr;
        Vec3 q0 = p0, q1 = p1;
        if (p.size() > 2 && p[2].isList() && !p[2].items.empty()) pointOf(p[2].items[0], &q0);
        if (p.size() > 3 && p[3].isList() && !p[3].items.empty()) pointOf(p[3].items[0], &q1);
        const bool agree = p.size() > 4 ? p[4].boolValue() : true;
        sampleCurve(basis, q0, q1, sameSense == agree, out, depth + 1);
        return;
    }

    if (curve->is("SURFACE_CURVE") || curve->is("SEAM_CURVE") || curve->is("INTERSECTION_CURVE") ||
        curve->is("BOUNDED_SURFACE_CURVE")) {
        const std::vector<Value>& p = curve->params();
        if (p.size() > 1) {
            sampleCurve(res(p[1]), p0, p1, sameSense, out, depth + 1);
            return;
        }
    }

    if (curve->is("COMPOSITE_CURVE")) {
        const std::vector<Value>& p = curve->params();
        if (p.size() > 1 && p[1].isList()) {
            for (const Value& v : p[1].items) {
                const Entity* seg = res(v);
                if (!seg) continue;
                const std::vector<Value>& sp = seg->params();
                if (sp.size() < 3) continue;
                const bool segSense = sp[1].boolValue();
                std::vector<Vec3> segPts;
                sampleCurve(res(sp[2]), p0, p1, segSense, &segPts, depth + 1);
                for (const Vec3& q : segPts) appendUnique(out, q, m_weldTol);
            }
            if (!sameSense) std::reverse(out->begin(), out->end());
            if (!out->empty()) return;
        }
    }

    BSpline sp;
    if (readBSpline(curve, &sp)) {
        std::vector<Vec3> pts;
        sampleBSpline(sp, sameSense ? p0 : p1, sameSense ? p1 : p0, &pts);
        if (!sameSense) std::reverse(pts.begin(), pts.end());
        for (const Vec3& q : pts) appendUnique(out, q, m_weldTol);
        if (out->size() >= 2) return;
    }

    appendUnique(out, p0, m_weldTol);
    appendUnique(out, p1, m_weldTol);
}

bool Builder::loopPoints(const Entity* loop, std::vector<Vec3>* pts, const Mat4& xf) {
    if (!loop) return false;

    if (loop->is("POLY_LOOP")) {
        const std::vector<Value>& p = loop->params();
        if (p.size() < 2 || !p[1].isList()) return false;
        for (const Value& v : p[1].items) {
            Vec3 q;
            if (pointOf(v, &q)) appendUnique(pts, q, m_weldTol);
        }
        if (m_emitEdges) {
            for (std::size_t i = 1; i < pts->size(); ++i) {
                M.addSegment(xf.point((*pts)[i - 1]), xf.point((*pts)[i]));
            }
            if (pts->size() > 2) M.addSegment(xf.point(pts->back()), xf.point(pts->front()));
        }
        return pts->size() >= 3;
    }

    if (!loop->is("EDGE_LOOP")) return false;
    const std::vector<Value>& p = loop->params();
    if (p.size() < 2 || !p[1].isList()) return false;

    for (const Value& v : p[1].items) {
        const Entity* oriented = res(v);
        if (!oriented) continue;
        const std::vector<Value>& op = oriented->params();
        if (op.size() < 5) continue;
        const Entity* edge = res(op[3]);
        if (!edge) continue;
        const bool orientation = op[4].boolValue();

        const std::vector<Vec3>* sampled = edgePoints(edge);
        if (!sampled || sampled->size() < 2) continue;

        if (m_emitEdges && m_edgeEmitted.insert(edge->id).second) {
            const std::vector<Value>& ep = edge->params();
            const Entity* basis = ep.size() > 3 ? basisCurve(res(ep[3])) : nullptr;
            // Solo las rectas ofrecen extremos y puntos medios para medir.
            const bool curved = basis && !basis->is("LINE") && !basis->is("POLYLINE");
            for (std::size_t i = 1; i < sampled->size(); ++i) {
                M.addSegment(xf.point((*sampled)[i - 1]), xf.point((*sampled)[i]), curved);
            }
            noteCircle(edge, xf);
        }
        if (orientation) {
            for (const Vec3& q : *sampled) appendUnique(pts, q, m_weldTol);
        } else {
            for (auto it = sampled->rbegin(); it != sampled->rend(); ++it) {
                appendUnique(pts, *it, m_weldTol);
            }
        }
    }
    if (pts->size() > 2 && distance(pts->front(), pts->back()) <= m_weldTol) pts->pop_back();

    // Un contorno con decenas de miles de puntos dispara el coste del recorte;
    // se diezma de forma uniforme, que a esa densidad no se nota.
    const std::size_t maxLoopPoints = 6000;
    if (pts->size() > maxLoopPoints) {
        const std::size_t stride = pts->size() / maxLoopPoints + 1;
        std::vector<Vec3> reduced;
        reduced.reserve(pts->size() / stride + 2);
        for (std::size_t i = 0; i < pts->size(); i += stride) reduced.push_back((*pts)[i]);
        pts->swap(reduced);
    }
    return pts->size() >= 3;
}

// --- surfaces and faces -----------------------------------------------------

bool Builder::surfaceOf(const Entity* surf, Surface* out) const {
    if (!surf) return false;
    const std::vector<Value>& p = surf->params();

    if (surf->is("PLANE")) {
        out->type = Surface::Type::Plane;
        return p.size() > 1 && frameOf(p[1], &out->frame);
    }
    if (surf->is("CYLINDRICAL_SURFACE")) {
        out->type = Surface::Type::Cylinder;
        out->radius = numOf(p, 2, 1.0);
        return p.size() > 2 && frameOf(p[1], &out->frame);
    }
    if (surf->is("CONICAL_SURFACE")) {
        out->type = Surface::Type::Cone;
        out->radius = numOf(p, 2, 0.0);
        out->halfAngle = numOf(p, 3, 0.0);
        return p.size() > 3 && frameOf(p[1], &out->frame);
    }
    if (surf->is("SPHERICAL_SURFACE")) {
        out->type = Surface::Type::Sphere;
        out->radius = numOf(p, 2, 1.0);
        return p.size() > 2 && frameOf(p[1], &out->frame);
    }
    if (surf->is("TOROIDAL_SURFACE")) {
        out->type = Surface::Type::Torus;
        out->radius = numOf(p, 2, 1.0);
        out->minorRadius = numOf(p, 3, 0.1);
        return p.size() > 3 && frameOf(p[1], &out->frame);
    }
    return false;  // B-spline and swept surfaces use the planar fallback
}

// Grid spacing that keeps the chord error under the deflection tolerance.
void Builder::surfaceSteps(const Surface& surf, const std::vector<Vec2>& domain, double* uStep,
                           double* vStep) const {
    auto angular = [&](double radius) {
        if (radius <= 1e-12) return kPi / 6.0;
        const double ratio = std::max(0.0, 1.0 - m_tol / radius);
        const double step = 2.0 * std::acos(std::min(1.0, ratio));
        return std::max(2 * kPi / 256.0, std::min(kPi / 6.0, step));
    };

    *uStep = 0.0;
    *vStep = 0.0;
    switch (surf.type) {
        case Surface::Type::Cylinder:
            *uStep = angular(surf.radius);
            break;
        case Surface::Type::Cone: {
            double maxRadius = std::fabs(surf.radius);
            const double slope = std::tan(surf.halfAngle);
            for (const Vec2& p : domain) {
                maxRadius = std::max(maxRadius, std::fabs(surf.radius + p.y * slope));
            }
            *uStep = angular(maxRadius);
            break;
        }
        case Surface::Type::Sphere:
            *uStep = angular(surf.radius);
            *vStep = *uStep;
            break;
        case Surface::Type::Torus:
            *uStep = angular(surf.radius + surf.minorRadius);
            *vStep = angular(surf.minorRadius);
            break;
        case Surface::Type::Plane:
        case Surface::Type::Freeform:
            break;
    }
}

void Builder::addPlanarFallback(const std::vector<std::vector<Vec3>>& loops, const Mat4& xf,
                                bool flipped) {
    if (loops.empty() || loops[0].size() < 3) { ++M.facesFailed; return; }

    // Newell's method gives a stable normal even for slightly non-planar loops.
    Vec3 n;
    Vec3 centroid;
    int count = 0;
    for (const auto& loop : loops) {
        for (std::size_t i = 0; i < loop.size(); ++i) {
            const Vec3& a = loop[i];
            const Vec3& b = loop[(i + 1) % loop.size()];
            n.x += (a.y - b.y) * (a.z + b.z);
            n.y += (a.z - b.z) * (a.x + b.x);
            n.z += (a.x - b.x) * (a.y + b.y);
        }
    }
    for (const Vec3& p : loops[0]) { centroid += p; ++count; }
    if (count == 0 || length(n) < 1e-18) { ++M.facesFailed; return; }
    centroid = centroid * (1.0 / count);

    const Frame f = makeFrame(centroid, normalize(n), loops[0][0] - centroid);

    std::vector<std::vector<Vec2>> uvLoops;
    std::vector<Vec3> flat;
    for (const auto& loop : loops) {
        std::vector<Vec2> uv;
        for (const Vec3& p : loop) {
            const Vec3 d = p - f.origin;
            uv.emplace_back(dot(d, f.x), dot(d, f.y));
            flat.push_back(p);
        }
        uvLoops.push_back(std::move(uv));
    }

    std::vector<Vec2> verts;
    std::vector<std::array<int, 3>> tris;
    std::vector<int> source;
    if (!triangulatePolygon(uvLoops, &verts, &tris, &source)) { ++M.facesFailed; return; }

    Vec3 normalWorld = normalize(xf.direction(f.z));
    if (flipped) normalWorld = -normalWorld;

    std::vector<std::uint32_t> ids(verts.size());
    for (std::size_t i = 0; i < verts.size(); ++i) {
        const int src = i < source.size() ? source[i] : -1;
        const Vec3 p = (src >= 0 && static_cast<std::size_t>(src) < flat.size())
                           ? flat[src]
                           : f.toWorld(Vec3(verts[i].x, verts[i].y, 0));
        ids[i] = M.addVertex(xf.point(p), normalWorld);
    }
    for (const auto& t : tris) {
        const Vec3 a = M.positions[ids[t[0]]];
        const Vec3 b = M.positions[ids[t[1]]];
        const Vec3 c = M.positions[ids[t[2]]];
        if (dot(cross(b - a, c - a), normalWorld) >= 0) {
            M.addTriangle(ids[t[0]], ids[t[1]], ids[t[2]]);
        } else {
            M.addTriangle(ids[t[0]], ids[t[2]], ids[t[1]]);
        }
    }
    ++M.faces;
    ++M.facesApproximated;
}

// Closed surfaces (a whole sphere or torus) are written with a VERTEX_LOOP:
// the face is the entire natural parameter domain, with nothing trimmed away.
void Builder::addFullSurface(const Surface& surf, const Mat4& xf) {
    double vLo = 0.0, vHi = 0.0;
    if (surf.type == Surface::Type::Sphere) {
        vLo = -kPi * 0.5;
        vHi = kPi * 0.5;
    } else if (surf.type == Surface::Type::Torus) {
        vLo = -kPi;
        vHi = kPi;
    } else {
        ++M.facesFailed;
        return;
    }

    std::vector<Vec2> domain = {Vec2(-kPi, vLo), Vec2(kPi, vLo), Vec2(kPi, vHi), Vec2(-kPi, vHi)};
    double uStep = 0.0, vStep = 0.0;
    surfaceSteps(surf, domain, &uStep, &vStep);

    std::vector<Vec2> verts;
    std::vector<std::array<int, 3>> tris;
    if (!triangulateGrid(domain, uStep, vStep, &verts, &tris)) { ++M.facesFailed; return; }

    std::vector<std::uint32_t> ids(verts.size());
    for (std::size_t i = 0; i < verts.size(); ++i) {
        const Vec3 p = surf.eval(verts[i].x, verts[i].y);
        const Vec3 n = surf.normal(verts[i].x, verts[i].y);
        ids[i] = M.addVertex(xf.point(p), normalize(xf.direction(n)));
    }
    for (const auto& t : tris) {
        const Vec3 a = M.positions[ids[t[0]]];
        const Vec3 b = M.positions[ids[t[1]]];
        const Vec3 c = M.positions[ids[t[2]]];
        const Vec3 shade = M.normals[ids[t[0]]] + M.normals[ids[t[1]]] + M.normals[ids[t[2]]];
        if (dot(cross(b - a, c - a), shade) >= 0) {
            M.addTriangle(ids[t[0]], ids[t[1]], ids[t[2]]);
        } else {
            M.addTriangle(ids[t[0]], ids[t[2]], ids[t[1]]);
        }
    }
    ++M.faces;
}

void Builder::addTessellated(const Surface& surf, const std::vector<std::vector<Vec3>>& loops,
                             const Mat4& xf) {
    if (loops.empty() || loops[0].size() < 3) { ++M.facesFailed; return; }

    // Project the loops into parameter space, unwrapping periodic directions so
    // an edge that crosses the seam stays continuous.
    std::vector<std::vector<Vec2>> uvLoops;
    std::vector<std::vector<Vec3>> loopPts;
    double outerU0 = 0.0, outerU1 = 0.0;

    for (std::size_t li = 0; li < loops.size(); ++li) {
        const std::vector<Vec3>& loop = loops[li];
        std::vector<Vec2> uv;
        uv.reserve(loop.size());
        double prevU = 0.0, prevV = 0.0;
        for (std::size_t i = 0; i < loop.size(); ++i) {
            Vec2 t = surf.invert(loop[i]);
            if (i > 0) {
                if (surf.uPeriodic()) {
                    while (t.x - prevU > kPi) t.x -= 2 * kPi;
                    while (prevU - t.x > kPi) t.x += 2 * kPi;
                }
                if (surf.vPeriodic()) {
                    while (t.y - prevV > kPi) t.y -= 2 * kPi;
                    while (prevV - t.y > kPi) t.y += 2 * kPi;
                }
            }
            prevU = t.x;
            prevV = t.y;
            uv.push_back(t);
        }
        // A closed loop that wraps the seam ends one period away from its start.
        if (surf.uPeriodic() && uv.size() > 2) {
            const double wrap = uv.back().x - uv.front().x;
            if (std::fabs(std::fabs(wrap) - 2 * kPi) < 0.35) {
                // keep as is: the loop legitimately spans the full period
            }
        }

        double u0 = 1e300, u1 = -1e300;
        for (const Vec2& t : uv) { u0 = std::min(u0, t.x); u1 = std::max(u1, t.x); }
        if (li == 0) {
            outerU0 = u0;
            outerU1 = u1;
        } else if (surf.uPeriodic()) {
            // Shift holes into the same period as the outer loop.
            const double center = (u0 + u1) * 0.5;
            const double target = (outerU0 + outerU1) * 0.5;
            const double shift = std::round((target - center) / (2 * kPi)) * 2 * kPi;
            if (shift != 0.0) {
                for (Vec2& t : uv) t.x += shift;
            }
        }
        uvLoops.push_back(std::move(uv));
        loopPts.push_back(loop);
    }

    std::vector<Vec2> verts;
    std::vector<std::array<int, 3>> tris;
    std::vector<int> source;
    std::vector<Vec3> loopFlat;
    for (const auto& loop : loopPts) {
        for (const Vec3& p : loop) loopFlat.push_back(p);
    }
    std::vector<Vec3> exact;
    std::vector<char> hasExact;

    if (surf.type == Surface::Type::Plane) {
        if (!triangulatePolygon(uvLoops, &verts, &tris, &source)) { ++M.facesFailed; return; }
        // Keep the exact 3D points of the boundary; source maps output vertices
        // back to them because the triangulator may re-orient the loops.
        exact.assign(verts.size(), Vec3());
        hasExact.assign(verts.size(), 0);
        for (std::size_t i = 0; i < verts.size(); ++i) {
            const int src = i < source.size() ? source[i] : -1;
            if (src >= 0 && static_cast<std::size_t>(src) < loopFlat.size()) {
                exact[i] = loopFlat[src];
                hasExact[i] = 1;
            }
        }
    } else {
        std::vector<Vec2> merged;
        if (!mergeLoops(uvLoops, &merged, nullptr)) { ++M.facesFailed; return; }
        double uStep = 0.0, vStep = 0.0;
        surfaceSteps(surf, merged, &uStep, &vStep);
        if (!triangulateGrid(merged, uStep, vStep, &verts, &tris) &&
            !triangulatePolygon(uvLoops, &verts, &tris, &source)) {
            ++M.facesFailed;
            return;
        }
    }

    auto vertexAt = [&](std::size_t i) -> Vec3 {
        if (i < hasExact.size() && hasExact[i]) return exact[i];
        return surf.eval(verts[i].x, verts[i].y);
    };

    std::vector<std::uint32_t> ids(verts.size());
    for (std::size_t i = 0; i < verts.size(); ++i) {
        const Vec3 p = vertexAt(i);
        Vec3 n = surf.normal(verts[i].x, verts[i].y);
        ids[i] = M.addVertex(xf.point(p), normalize(xf.direction(n)));
    }
    for (const auto& t : tris) {
        const Vec3 a = M.positions[ids[t[0]]];
        const Vec3 b = M.positions[ids[t[1]]];
        const Vec3 c = M.positions[ids[t[2]]];
        const Vec3 geo = cross(b - a, c - a);
        const Vec3 shade = M.normals[ids[t[0]]] + M.normals[ids[t[1]]] + M.normals[ids[t[2]]];
        if (dot(geo, shade) >= 0) {
            M.addTriangle(ids[t[0]], ids[t[1]], ids[t[2]]);
        } else {
            M.addTriangle(ids[t[0]], ids[t[2]], ids[t[1]]);
        }
    }
    ++M.faces;
}

// --- superficies libres -------------------------------------------------------

// Una superficie recortada por parametros o por curvas: la cara ya trae su
// propio contorno, basta la superficie de base.
const Entity* Builder::basisSurface(const Entity* surf) const {
    for (int depth = 0; surf && depth < 8; ++depth) {
        if (!surf->is("RECTANGULAR_TRIMMED_SURFACE") && !surf->is("CURVE_BOUNDED_SURFACE")) break;
        const std::vector<Value>& p = surf->params();
        surf = p.size() > 1 ? res(p[1]) : nullptr;
    }
    return surf;
}

bool Builder::readBSplineSurface(const Entity* surf, NurbsSurface* out) const {
    // Igual que las curvas: en la entidad simple el primer parametro es el
    // nombre; en la compleja cada parte trae solo lo suyo.
    const std::vector<Value>* base = surf->part("B_SPLINE_SURFACE_WITH_KNOTS");
    const std::vector<Value>* common = surf->part("B_SPLINE_SURFACE");
    if (!common) common = base;
    if (!common) common = surf->part("BEZIER_SURFACE");
    if (!common) common = surf->part("UNIFORM_SURFACE");
    if (!common) common = surf->part("QUASI_UNIFORM_SURFACE");
    if (!common || common->empty()) return false;
    const std::size_t off = (*common)[0].kind == Value::Kind::String ? 1 : 0;
    if (common->size() < off + 3) return false;

    out->degreeU = static_cast<int>(numOf(*common, off, 0));
    out->degreeV = static_cast<int>(numOf(*common, off + 1, 0));
    const Value& grid = (*common)[off + 2];
    if (out->degreeU < 1 || out->degreeV < 1 || !grid.isList() || grid.items.empty()) return false;
    out->countU = static_cast<int>(grid.items.size());
    out->countV = grid.items[0].isList() ? static_cast<int>(grid.items[0].items.size()) : 0;
    if (out->countV < 2) return false;
    out->controls.reserve(static_cast<std::size_t>(out->countU) * out->countV);
    for (const Value& row : grid.items) {
        if (!row.isList() || static_cast<int>(row.items.size()) != out->countV) return false;
        for (const Value& v : row.items) {
            Vec3 q;
            if (!pointOf(v, &q)) return false;
            out->controls.push_back(q);
        }
    }

    const std::vector<Value>* rational = surf->part("RATIONAL_B_SPLINE_SURFACE");
    if (rational && !rational->empty() && rational->back().isList()) {
        for (const Value& row : rational->back().items) {
            if (!row.isList()) break;
            for (const Value& w : row.items) out->weights.push_back(w.num);
        }
        if (out->weights.size() != out->controls.size()) out->weights.clear();
    }

    auto expand = [](const Value& mult, const Value& knots, std::vector<double>* outKnots) {
        if (!mult.isList() || !knots.isList() || mult.items.size() != knots.items.size()) return;
        for (std::size_t i = 0; i < knots.items.size(); ++i) {
            const int count = static_cast<int>(mult.items[i].num);
            for (int c = 0; c < count; ++c) outKnots->push_back(knots.items[i].num);
        }
    };
    if (base) {
        const std::size_t k = base == common ? off + 7 : 0;
        if (base->size() > k + 3) {
            expand((*base)[k], (*base)[k + 2], &out->knotsU);
            expand((*base)[k + 1], (*base)[k + 3], &out->knotsV);
        }
    }
    auto clamped = [](int count, int degree, std::vector<double>* knots) {
        knots->clear();
        for (int i = 0; i <= degree; ++i) knots->push_back(0.0);
        for (int i = 1; i < count - degree; ++i) knots->push_back(static_cast<double>(i) / (count - degree));
        for (int i = 0; i <= degree; ++i) knots->push_back(1.0);
    };
    if (out->knotsU.size() != static_cast<std::size_t>(out->countU + out->degreeU + 1)) {
        clamped(out->countU, out->degreeU, &out->knotsU);
    }
    if (out->knotsV.size() != static_cast<std::size_t>(out->countV + out->degreeV + 1)) {
        clamped(out->countV, out->degreeV, &out->knotsV);
    }
    return out->valid();
}

bool Builder::sweptCurveOf(const Entity* curve, SweptCurve* out) const {
    curve = basisCurve(curve);
    if (!curve) return false;
    const std::vector<Value>& p = curve->params();
    if (curve->is("LINE")) {
        if (p.size() < 3 || !pointOf(p[1], &out->origin)) return false;
        const Entity* vec = res(p[2]);
        const std::vector<Value>* vp = vec ? vec->part("VECTOR") : nullptr;
        Vec3 dir;
        if (!vp || vp->size() < 3 || !dirOf((*vp)[1], &dir) || length(dir) < 1e-300) return false;
        out->kind = SweptCurve::Kind::Line;
        out->direction = normalize(dir) * numOf(*vp, 2, 1.0);
        return length(out->direction) > 1e-300;
    }
    if (curve->is("CIRCLE") || curve->is("ELLIPSE")) {
        if (p.size() < 3 || !frameOf(p[1], &out->frame)) return false;
        out->kind = SweptCurve::Kind::Conic;
        out->r1 = numOf(p, 2, 0.0);
        out->r2 = curve->is("ELLIPSE") ? numOf(p, 3, out->r1) : out->r1;
        return out->r1 > 0 && out->r2 > 0;
    }
    if (curve->is("POLYLINE")) {
        if (p.size() < 2 || !p[1].isList()) return false;
        NurbsCurve& s = out->spline;
        for (const Value& v : p[1].items) {
            Vec3 q;
            if (pointOf(v, &q)) s.controls.push_back(q);
        }
        const int n = static_cast<int>(s.controls.size());
        if (n < 2) return false;
        s.degree = 1;
        s.knots.push_back(0.0);
        for (int i = 0; i < n; ++i) s.knots.push_back(static_cast<double>(i));
        s.knots.push_back(static_cast<double>(n - 1));
        out->kind = SweptCurve::Kind::Spline;
        return s.valid();
    }
    BSpline sp;
    if (!readBSpline(curve, &sp)) return false;
    out->kind = SweptCurve::Kind::Spline;
    out->spline.degree = sp.degree;
    out->spline.knots = sp.knots;
    out->spline.weights = sp.weights;
    out->spline.controls = sp.cps;
    return out->spline.valid();
}

std::shared_ptr<const ParamSurface> Builder::paramSurfaceOf(const Entity* surf, int depth) {
    surf = basisSurface(surf);
    if (!surf || depth > 6) return nullptr;
    const auto hit = m_shared->surfaces.find(surf->id);
    if (hit != m_shared->surfaces.end()) return hit->second;

    std::shared_ptr<const ParamSurface> result;
    const std::vector<Value>& p = surf->params();
    NurbsSurface nurbs;
    SweptCurve curve;
    Surface analytic;
    if (readBSplineSurface(surf, &nurbs)) {
        result = makeNurbsSurface(nurbs);
    } else if (surf->is("SURFACE_OF_REVOLUTION")) {
        const Entity* axis = p.size() > 2 ? res(p[2]) : nullptr;
        const std::vector<Value>* ap = axis ? axis->part("AXIS1_PLACEMENT") : nullptr;
        Vec3 origin, dir(0, 0, 1);
        if (ap && ap->size() > 1 && pointOf((*ap)[1], &origin) && sweptCurveOf(res(p[1]), &curve)) {
            if (ap->size() > 2) dirOf((*ap)[2], &dir);
            result = makeRevolution(curve, origin, dir);
        }
    } else if (surf->is("SURFACE_OF_LINEAR_EXTRUSION")) {
        const Entity* vec = p.size() > 2 ? res(p[2]) : nullptr;
        const std::vector<Value>* vp = vec ? vec->part("VECTOR") : nullptr;
        Vec3 dir;
        if (vp && vp->size() > 2 && dirOf((*vp)[1], &dir) && length(dir) > 1e-300 &&
            sweptCurveOf(res(p[1]), &curve)) {
            result = makeExtrusion(curve, normalize(dir) * numOf(*vp, 2, 1.0));
        }
    } else if (surf->is("OFFSET_SURFACE")) {
        const Entity* basis = p.size() > 1 ? res(p[1]) : nullptr;
        std::shared_ptr<const ParamSurface> base = paramSurfaceOf(basis, depth + 1);
        if (base) result = makeOffset(base, numOf(p, 2, 0.0));
    } else if (surfaceOf(surf, &analytic)) {
        result = makeAnalytic(analytic);
    }
    m_shared->surfaces.emplace(surf->id, result);
    return result;
}

// Paso de la rejilla en (u,v): flecha de cuerda por debajo de la tolerancia y
// un tope al giro de la normal por celda, para que las piezas chicas de un
// ensamble grande no salgan facetadas. El tope crece con la calidad pedida:
// unos 23 grados en el visor (0.0008), hasta 46 en las miniaturas.
void Builder::paramSteps(const ParamSurface& S, double u0, double u1, double v0, double v1,
                         double* uStep, double* vStep) const {
    const double spanU = std::max(u1 - u0, 0.0), spanV = std::max(v1 - v0, 0.0);
    double Lu = std::max(spanU, 1e-300), Lv = std::max(spanV, 1e-300);
    const int N = 7;
    const double maxAngle = std::max(0.4, std::min(0.8, 0.4 * std::sqrt(m_quality / 0.0008)));
    const double hu = spanU / (2.0 * N), hv = spanV / (2.0 * N);
    auto limit = [&](const Vec3& a, const Vec3& s0, const Vec3& b, double h, double* L) {
        const Vec3 d1 = (b - a) * (0.5 / h);
        const Vec3 d2 = (a - s0 * 2.0 + b) * (1.0 / (h * h));
        const double sp2 = dot(d1, d1);
        if (sp2 <= 1e-300) return;
        // Solo la parte de S'' normal a la curva aleja la cuerda.
        const Vec3 bend = d2 - d1 * (dot(d1, d2) / sp2);
        const double b2 = length(bend);
        if (b2 <= 1e-300) return;
        *L = std::min(*L, std::sqrt(8.0 * m_tol / b2));
        const double sp = std::sqrt(sp2);
        *L = std::min(*L, maxAngle * sp / b2);  // curvatura = |bend| / |S'|^2
    };
    for (int i = 0; i < N; ++i) {
        for (int j = 0; j < N; ++j) {
            const double u = u0 + (2 * i + 1) * hu;
            const double v = v0 + (2 * j + 1) * hv;
            const Vec3 s0 = S.point(u, v);
            if (hu > 0) limit(S.point(u - hu, v), s0, S.point(u + hu, v), hu, &Lu);
            if (hv > 0) limit(S.point(u, v - hv), s0, S.point(u, v + hv), hv, &Lv);
        }
    }
    *uStep = std::max(Lu, spanU / 400.0);
    *vStep = std::max(Lv, spanV / 400.0);
}

// Cara sobre una superficie libre: el contorno se lleva a (u,v) invirtiendo
// cada punto, se arreglan los polos y las caras cerradas sin costura, y se
// malla con la misma rejilla recortada que las analiticas.
bool Builder::addParametric(const ParamSurface& S, const std::vector<std::vector<Vec3>>& loops,
                            const Mat4& xf, bool flipped) {
    BBox box;
    for (const auto& loop : loops) {
        for (const Vec3& q : loop) box.add(q);
    }
    const double faceSize = box.valid() ? std::max(box.diagonal(), m_weldTol) : m_modelSize;
    const double accept = std::max(m_tol * 0.25, m_weldTol);
    const double poleTol = std::max(faceSize * 1e-5, accept);

    // En un polo la superficie no se mueve al cambiar u (o v): ese parametro
    // queda indefinido y el punto se reemplaza por el tramo del polo.
    // Se recorre todo el dominio (no t.x + algo: en un borde acotado eso se
    // recortaria al mismo punto y cualquier borde pareceria un polo).
    auto collapsedU = [&](const Vec2& t, const Vec3& q) {
        if (!S.finiteU()) return false;
        for (int k = 0; k < 4; ++k) {
            if (distance(S.point(S.uLo + S.spanU() * (k + 0.5) / 4.0, t.y), q) > poleTol) return false;
        }
        return true;
    };
    auto collapsedV = [&](const Vec2& t, const Vec3& q) {
        if (!S.finiteV()) return false;
        for (int k = 0; k < 4; ++k) {
            if (distance(S.point(t.x, S.vLo + S.spanV() * (k + 0.5) / 4.0), q) > poleTol) return false;
        }
        return true;
    };

    struct UvLoop {
        std::vector<Vec2> pts;
        int wrapU = 0;  // +1/-1: da una vuelta completa en u, en ese sentido
        int wrapV = 0;
    };
    std::vector<UvLoop> uvLoops;
    for (const auto& loop : loops) {
        const std::size_t n = loop.size();
        std::vector<Vec2> uv(n);
        std::vector<char> poleU(n, 0), poleV(n, 0);
        Vec2 hint;
        bool haveHint = false;
        for (std::size_t i = 0; i < n; ++i) {
            uv[i] = S.invert(loop[i], haveHint ? &hint : nullptr, accept);
            poleU[i] = collapsedU(uv[i], loop[i]) ? 1 : 0;
            poleV[i] = !poleU[i] && collapsedV(uv[i], loop[i]) ? 1 : 0;
            if (!poleU[i] && !poleV[i]) {
                hint = uv[i];
                haveHint = true;
            }
        }
        // Continuidad a traves de la costura de las direcciones periodicas.
        auto unwrap = [&](bool alongU) {
            const double period = alongU ? S.uPeriod : S.vPeriod;
            if (period <= 0) return;
            const std::vector<char>& skip = alongU ? poleU : poleV;
            bool have = false;
            double prev = 0.0;
            for (std::size_t i = 0; i < n; ++i) {
                if (skip[i]) continue;
                double& c = alongU ? uv[i].x : uv[i].y;
                if (have) c = nearestPeriod(c, prev, period);
                prev = c;
                have = true;
            }
        };
        unwrap(true);
        unwrap(false);

        UvLoop L;
        for (std::size_t i = 0; i < n; ++i) {
            if (!poleU[i] && !poleV[i]) {
                L.pts.push_back(uv[i]);
                continue;
            }
            std::size_t j = i, k = i;
            bool foundPrev = false, foundNext = false;
            for (std::size_t s = 1; s < n && !foundPrev; ++s) {
                j = (i + n - s) % n;
                foundPrev = !poleU[j] && !poleV[j];
            }
            for (std::size_t s = 1; s < n && !foundNext; ++s) {
                k = (i + s) % n;
                foundNext = !poleU[k] && !poleV[k];
            }
            if (!foundPrev || !foundNext) {
                L.pts.push_back(uv[i]);
                continue;
            }
            Vec2 a = uv[i], b = uv[i];
            if (poleU[i]) {
                a.x = uv[j].x;
                b.x = k > i ? uv[k].x : nearestPeriod(uv[k].x, uv[j].x, S.uPeriod);
            } else {
                a.y = uv[j].y;
                b.y = k > i ? uv[k].y : nearestPeriod(uv[k].y, uv[j].y, S.vPeriod);
            }
            L.pts.push_back(a);
            if (length(b - a) > 1e-12) L.pts.push_back(b);
        }
        if (L.pts.size() < 2) continue;
        if (S.uPeriod > 0) {
            const double m = std::round((L.pts.front().x - L.pts.back().x) / S.uPeriod);
            L.wrapU = m == 0 ? 0 : (m < 0 ? 1 : -1);
        }
        if (S.vPeriod > 0) {
            const double m = std::round((L.pts.front().y - L.pts.back().y) / S.vPeriod);
            L.wrapV = m == 0 ? 0 : (m < 0 ? 1 : -1);
        }
        uvLoops.push_back(std::move(L));
    }

    std::vector<std::vector<Vec2>> polys;
    if (loops.empty()) {
        // Cara sin contorno: todo el dominio (esfera o toro completos).
        if (!S.finiteU() || !S.finiteV()) return false;
        polys.push_back({Vec2(S.uLo, S.vLo), Vec2(S.uLo + S.spanU(), S.vLo),
                         Vec2(S.uLo + S.spanU(), S.vLo + S.spanV()), Vec2(S.uLo, S.vLo + S.spanV())});
    } else if (uvLoops.empty()) {
        return false;
    } else {
        // Contornos que dan la vuelta completa (cara cerrada sin arista de
        // costura): se trabaja en coordenadas (a,b), con a la direccion en la
        // que dan la vuelta.
        bool alongU = true;
        std::vector<std::size_t> wrapping;
        for (std::size_t i = 0; i < uvLoops.size(); ++i) {
            if (uvLoops[i].wrapU) wrapping.push_back(i);
        }
        if (wrapping.empty()) {
            alongU = false;
            for (std::size_t i = 0; i < uvLoops.size(); ++i) {
                if (uvLoops[i].wrapV) wrapping.push_back(i);
            }
        }
        auto swapped = [&](Vec2 q) { return alongU ? q : Vec2(q.y, q.x); };
        const double P = alongU ? S.uPeriod : S.vPeriod;

        std::vector<char> used(uvLoops.size(), 0);
        if (wrapping.empty()) {
            polys.push_back(uvLoops[0].pts);
            used[0] = 1;
        } else {
            used[wrapping[0]] = 1;
            if (wrapping.size() >= 2) used[wrapping[1]] = 1;
            auto toPath = [&](const UvLoop& L) {
                // Polilinea abierta en (a,b) que avanza un periodo en +a desde
                // su primer punto.
                std::vector<Vec2> path;
                for (const Vec2& q : L.pts) path.push_back(swapped(q));
                const int dir = alongU ? L.wrapU : L.wrapV;
                path.push_back(Vec2(path[0].x + dir * P, path[0].y));
                if (dir < 0) {
                    std::reverse(path.begin(), path.end());
                    for (Vec2& q : path) q.x += P;
                }
                return path;
            };
            std::vector<Vec2> A = toPath(uvLoops[wrapping[0]]);
            const double U = A.front().x;
            std::vector<Vec2> outer = A;
            if (wrapping.size() >= 2) {
                // Franja entre dos contornos: el segundo se corta en [U, U+P].
                std::vector<Vec2> B = toPath(uvLoops[wrapping[1]]);
                const double shift = std::floor((U - B.front().x) / P) * P;
                std::vector<Vec2> two;
                for (const Vec2& q : B) two.push_back(Vec2(q.x + shift, q.y));
                for (std::size_t i = 1; i < B.size(); ++i) two.push_back(Vec2(B[i].x + shift + P, B[i].y));
                std::vector<Vec2> cut;
                bool started = false;
                for (std::size_t i = 0; i + 1 < two.size(); ++i) {
                    const Vec2 a = two[i], b = two[i + 1];
                    if (!started) {
                        if (a.x <= U && b.x > U) {
                            const double f = (U - a.x) / (b.x - a.x);
                            cut.push_back(Vec2(U, a.y + (b.y - a.y) * f));
                            started = true;
                        } else {
                            continue;
                        }
                    }
                    if (b.x < U + P) {
                        cut.push_back(b);
                    } else {
                        const double f = (U + P - a.x) / (b.x - a.x);
                        cut.push_back(Vec2(U + P, a.y + (b.y - a.y) * f));
                        break;
                    }
                }
                if (cut.size() < 2) return false;
                for (auto it = cut.rbegin(); it != cut.rend(); ++it) outer.push_back(*it);
            } else {
                // Un solo contorno: el otro borde de la cara es un polo (o el
                // borde del dominio) del lado donde queda la cara. El material
                // queda a la izquierda del contorno visto desde la normal de la
                // cara; en (u,v), a la izquierda si la cara no esta invertida.
                // Cambiar u por v refleja el plano.
                const int dir = alongU ? uvLoops[wrapping[0]].wrapU : uvLoops[wrapping[0]].wrapV;
                const bool high = ((dir > 0) != flipped) != !alongU;
                std::vector<double> sides = alongU ? S.uCollapseAt() : S.vCollapseAt();
                const bool bBounded = alongU ? (S.vBounded && S.vPeriod <= 0) : (S.uBounded && S.uPeriod <= 0);
                if (bBounded) {
                    sides.push_back(alongU ? S.vLo : S.uLo);
                    sides.push_back(alongU ? S.vHi : S.uHi);
                }
                const double bPeriod = alongU ? S.vPeriod : S.uPeriod;
                double bMin = 1e300, bMax = -1e300;
                for (const Vec2& q : A) {
                    bMin = std::min(bMin, q.y);
                    bMax = std::max(bMax, q.y);
                }
                const double eps = std::max(bMax - bMin, 1e-9) * 1e-6;
                bool found = false;
                double side = 0.0;
                for (double c : sides) {
                    // En una direccion periodica, la copia del polo mas cercana
                    // del lado que toca.
                    if (bPeriod > 0) {
                        c = nearestPeriod(c, high ? bMax : bMin, bPeriod);
                        if (high && c < bMax - eps) c += bPeriod;
                        if (!high && c > bMin + eps) c -= bPeriod;
                    }
                    if (high ? c < bMax - eps : c > bMin + eps) continue;
                    if (!found || (high ? c < side : c > side)) {
                        side = c;
                        found = true;
                    }
                }
                if (!found) return false;
                outer.push_back(Vec2(U + P, side));
                outer.push_back(Vec2(U, side));
            }
            std::vector<Vec2> back;
            for (const Vec2& q : outer) back.push_back(swapped(q));
            polys.push_back(std::move(back));
        }

        // Agujeros en el mismo periodo que el contorno exterior.
        BBox2 outerBox;
        for (const Vec2& q : polys[0]) outerBox.add(q);
        for (std::size_t i = 0; i < uvLoops.size(); ++i) {
            if (used[i]) continue;
            std::vector<Vec2> hole = uvLoops[i].pts;
            BBox2 hb;
            for (const Vec2& q : hole) hb.add(q);
            const Vec2 target = outerBox.center(), center = hb.center();
            const double su = S.uPeriod > 0 ? nearestPeriod(center.x, target.x, S.uPeriod) - center.x : 0.0;
            const double sv = S.vPeriod > 0 ? nearestPeriod(center.y, target.y, S.vPeriod) - center.y : 0.0;
            for (Vec2& q : hole) q = Vec2(q.x + su, q.y + sv);
            polys.push_back(std::move(hole));
        }
    }

    std::vector<Vec2> merged;
    if (!mergeLoops(polys, &merged, nullptr)) return false;
    BBox2 mb;
    for (const Vec2& q : merged) mb.add(q);
    double uStep = 0.0, vStep = 0.0;
    paramSteps(S, mb.lo.x, mb.hi.x, mb.lo.y, mb.hi.y, &uStep, &vStep);

    std::vector<Vec2> verts;
    std::vector<std::array<int, 3>> tris;
    if (!triangulateGrid(merged, uStep, vStep, &verts, &tris) &&
        !triangulatePolygon(polys, &verts, &tris, nullptr)) {
        return false;
    }

    std::vector<std::uint32_t> ids(verts.size());
    for (std::size_t i = 0; i < verts.size(); ++i) {
        const Vec3 p = S.point(verts[i].x, verts[i].y);
        Vec3 n = S.normal(verts[i].x, verts[i].y);
        if (flipped) n = -n;
        ids[i] = M.addVertex(xf.point(p), normalize(xf.direction(n)));
    }
    for (const auto& t : tris) {
        const Vec3 a = M.positions[ids[t[0]]];
        const Vec3 b = M.positions[ids[t[1]]];
        const Vec3 c = M.positions[ids[t[2]]];
        const Vec3 shade = M.normals[ids[t[0]]] + M.normals[ids[t[1]]] + M.normals[ids[t[2]]];
        if (dot(cross(b - a, c - a), shade) >= 0) {
            M.addTriangle(ids[t[0]], ids[t[1]], ids[t[2]]);
        } else {
            M.addTriangle(ids[t[0]], ids[t[2]], ids[t[1]]);
        }
    }
    ++M.faces;
    return true;
}

void Builder::buildFace(const Entity* face, const Mat4& xf) {
    faceDone();
    const std::size_t first = M.triangleCount();
    Surface surface;
    bool known = false;
    buildFaceTriangles(face, xf, &surface, &known);
    const std::size_t count = M.triangleCount() - first;
    if (count == 0) return;

    FaceFeature feature;
    feature.firstTriangle = static_cast<std::uint32_t>(first);
    feature.triangleCount = static_cast<std::uint32_t>(count);
    feature.kind = SurfaceKind::Plane;  // sin superficie reconocida se malla como plano
    if (known) {
        switch (surface.type) {
            case Surface::Type::Plane: feature.kind = SurfaceKind::Plane; break;
            case Surface::Type::Cylinder: feature.kind = SurfaceKind::Cylinder; break;
            case Surface::Type::Cone: feature.kind = SurfaceKind::Cone; break;
            case Surface::Type::Sphere: feature.kind = SurfaceKind::Sphere; break;
            case Surface::Type::Torus: feature.kind = SurfaceKind::Torus; break;
            case Surface::Type::Freeform: feature.kind = SurfaceKind::Other; break;
        }
        feature.radius = surface.radius * length(xf.direction(surface.frame.x));
        feature.axisOrigin = xf.point(surface.frame.origin);
        feature.axisDir = normalize(xf.direction(surface.frame.z));
    }
    M.features.faces.push_back(feature);
}

void Builder::buildFaceTriangles(const Entity* face, const Mat4& xf, Surface* surface, bool* known) {
    if (outOfTime()) return;
    const std::vector<Value>& p = face->params();
    if (p.size() < 3 || !p[1].isList()) return;

    std::vector<std::vector<Vec3>> loops;
    std::vector<char> isOuter;
    for (const Value& v : p[1].items) {
        const Entity* bound = res(v);
        if (!bound) continue;
        const std::vector<Value>& bp = bound->params();
        if (bp.size() < 2) continue;
        std::vector<Vec3> pts;
        if (!loopPoints(res(bp[1]), &pts, xf)) continue;
        const bool orientation = bp.size() > 2 ? bp[2].boolValue() : true;
        if (!orientation) std::reverse(pts.begin(), pts.end());
        loops.push_back(std::move(pts));
        isOuter.push_back(bound->is("FACE_OUTER_BOUND") ? 1 : 0);
    }
    const Entity* surfEntity = basisSurface(res(p[2]));
    const bool sameSense = p.size() > 3 ? p[3].boolValue() : true;
    auto markFreeform = [&]() {
        surface->type = Surface::Type::Freeform;
        *known = true;
    };
    if (loops.empty()) {
        Surface full;
        if (surfaceOf(surfEntity, &full)) {
            full.flipped = !sameSense;
            *surface = full;
            *known = true;
            addFullSurface(full, xf);
        } else if (std::shared_ptr<const ParamSurface> param = paramSurfaceOf(surfEntity)) {
            if (addParametric(*param, loops, xf, !sameSense)) markFreeform();
            else ++M.facesFailed;
        } else {
            ++M.facesFailed;
        }
        return;
    }

    // Put the outer boundary first; without the explicit flag use the largest loop.
    std::size_t outerIdx = 0;
    bool found = false;
    for (std::size_t i = 0; i < loops.size(); ++i) {
        if (isOuter[i]) { outerIdx = i; found = true; break; }
    }
    if (!found) {
        double best = -1.0;
        for (std::size_t i = 0; i < loops.size(); ++i) {
            BBox b;
            for (const Vec3& q : loops[i]) b.add(q);
            if (b.diagonal() > best) { best = b.diagonal(); outerIdx = i; }
        }
    }
    if (outerIdx != 0) std::swap(loops[0], loops[outerIdx]);

    Surface surf;
    if (surfaceOf(surfEntity, &surf)) {
        surf.flipped = !sameSense;
        *surface = surf;
        *known = true;
        // Las curvas van por el mismo camino que las superficies libres: asi
        // tambien resuelven polos (vertice del cono, eje de un toro huso) y
        // caras cerradas sin arista de costura. El plano usa los puntos
        // exactos del contorno.
        bool done = false;
        if (surf.type != Surface::Type::Plane) {
            std::shared_ptr<const ParamSurface> param = paramSurfaceOf(surfEntity);
            done = param && addParametric(*param, loops, xf, !sameSense);
        }
        if (!done) addTessellated(surf, loops, xf);
    } else if (std::shared_ptr<const ParamSurface> param = paramSurfaceOf(surfEntity)) {
        if (addParametric(*param, loops, xf, !sameSense)) markFreeform();
        else ++M.facesFailed;
    } else {
        addPlanarFallback(loops, xf, !sameSense);
    }
}

bool Builder::run(std::string* error, LoadStats* stats) {
    detectUnits();
    estimateSize();
    for (const auto& kv : F.entities()) {
        if (kv.second.is("ADVANCED_FACE") || kv.second.is("FACE_SURFACE")) ++m_facesTotal;
    }
    collectInstances();
    if (m_progress) m_progress->report(990);

    if (M.empty()) {
        if (error) *error = "el archivo no contiene solidos ni superficies reconocibles";
        return false;
    }
    if (stats) {
        stats->schema = F.schema();
        stats->name = F.name();
        stats->solids = M.solids;
        stats->faces = M.faces;
        stats->facesFailed = M.facesFailed;
        stats->facesApproximated = M.facesApproximated;
        stats->triangles = M.triangleCount();
        stats->deflection = m_tol;
        stats->truncated = m_truncated;
    }
    return true;
}

}  // namespace

bool buildMesh(const StepFile& file, Mesh* mesh, double quality, std::string* error,
               LoadStats* stats, int budgetMs) {
    Builder builder(file, mesh, quality, budgetMs);
    return builder.run(error, stats);
}

bool loadStepFile(const std::string& path, Mesh* mesh, std::string* error, LoadStats* stats,
                  double quality, int budgetMs) {
    StepFile file;
    if (!file.parseFile(path, error)) return false;
    return buildMesh(file, mesh, quality, error, stats, budgetMs);
}

bool loadStepMemory(const char* data, std::size_t len, Mesh* mesh, std::string* error,
                    LoadStats* stats, double quality, int budgetMs) {
    StepFile file;
    if (!file.parse(data, len, error)) return false;
    return buildMesh(file, mesh, quality, error, stats, budgetMs);
}

}  // namespace stp
