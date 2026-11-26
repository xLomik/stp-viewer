// Jerarquia de cajas (BVH) generica: la usan la seleccion por rayo y el
// enganche, que tienen que responder en milisegundos sobre millones de
// triangulos o segmentos.
#pragma once

#include <algorithm>
#include <cstdint>
#include <thread>
#include <vector>

#include "geom.h"
#include "parallel.h"

namespace stp {

class Bvh {
public:
    // boxOf(i, &lo, &hi) da la caja de la primitiva i. Con muchas primitivas
    // las cajas y los subarboles de arriba se arman en varios hilos.
    template <typename BoxOf>
    void build(std::size_t count, BoxOf boxOf, std::uint32_t leafSize = 8) {
        m_nodes.clear();
        m_order.resize(count);
        if (count == 0) return;
        std::vector<float> centers(count * 3);
        m_lo.resize(count);
        m_hi.resize(count);
        const int threads = count > 50000 ? loadThreads() : 1;
        parallelRanges(count, threads, [&](std::size_t begin, std::size_t end, int) {
            for (std::size_t i = begin; i < end; ++i) {
                m_order[i] = static_cast<std::uint32_t>(i);
                boxOf(i, &m_lo[i], &m_hi[i]);
                centers[3 * i] = static_cast<float>((m_lo[i].x + m_hi[i].x) * 0.5);
                centers[3 * i + 1] = static_cast<float>((m_lo[i].y + m_hi[i].y) * 0.5);
                centers[3 * i + 2] = static_cast<float>((m_lo[i].z + m_hi[i].z) * 0.5);
            }
        });
        int spawnDepth = 0;
        while ((1 << spawnDepth) < threads && spawnDepth < 4) ++spawnDepth;
        m_nodes.reserve(2 * count / leafSize + 2);
        buildRange(m_nodes, centers, 0, static_cast<std::uint32_t>(count), leafSize, spawnDepth);
        m_lo.clear();
        m_lo.shrink_to_fit();
        m_hi.clear();
        m_hi.shrink_to_fit();
    }

    bool empty() const { return m_nodes.empty(); }

    // enter(lo, hi) decide si se baja por un nodo; visit(i) recibe cada primitiva.
    template <typename Enter, typename Visit>
    void query(Enter enter, Visit visit) const {
        if (m_nodes.empty()) return;
        std::uint32_t stack[96];
        int top = 0;
        stack[top++] = 0;
        while (top > 0) {
            const std::uint32_t index = stack[--top];
            const Node& node = m_nodes[index];
            if (!enter(node.lo, node.hi)) continue;
            if (node.count > 0) {
                for (std::uint32_t i = node.start; i < node.start + node.count; ++i) visit(m_order[i]);
            } else if (top + 2 <= 96) {
                stack[top++] = node.right;
                stack[top++] = index + 1;
            }
        }
    }

private:
    struct Node {
        Vec3 lo, hi;
        std::uint32_t start = 0, count = 0;  // hoja si count > 0
        std::uint32_t right = 0;             // el hijo izquierdo es index + 1
    };

    // Agrega a nodes el subarbol de [start, end) en orden de profundidad (el
    // hijo izquierdo va justo despues del padre). Con spawnDepth > 0 el hijo
    // derecho se arma en otro hilo, en su propio vector, y se pega despues
    // corrigiendo sus indices.
    std::uint32_t buildRange(std::vector<Node>& nodes, const std::vector<float>& centers,
                             std::uint32_t start, std::uint32_t end, std::uint32_t leafSize,
                             int spawnDepth) {
        const std::uint32_t index = static_cast<std::uint32_t>(nodes.size());
        nodes.emplace_back();
        BBox bounds, middle;
        for (std::uint32_t i = start; i < end; ++i) {
            const std::uint32_t k = m_order[i];
            bounds.add(m_lo[k]);
            bounds.add(m_hi[k]);
            middle.add(Vec3(centers[3 * k], centers[3 * k + 1], centers[3 * k + 2]));
        }
        nodes[index].lo = bounds.lo;
        nodes[index].hi = bounds.hi;
        const Vec3 extent = middle.size();
        const int axis = extent.x >= extent.y && extent.x >= extent.z ? 0 : (extent.y >= extent.z ? 1 : 2);
        const double spread = axis == 0 ? extent.x : (axis == 1 ? extent.y : extent.z);
        if (end - start <= leafSize || spread <= 0) {
            nodes[index].start = start;
            nodes[index].count = end - start;
            return index;
        }
        const std::uint32_t mid = start + (end - start) / 2;
        std::nth_element(m_order.begin() + start, m_order.begin() + mid, m_order.begin() + end,
                         [&](std::uint32_t a, std::uint32_t b) {
                             return centers[3 * a + axis] < centers[3 * b + axis];
                         });
        if (spawnDepth > 0 && end - start > 20000) {
            // Los dos lados tocan rangos distintos de m_order: no hay carrera.
            std::vector<Node> rightNodes;
            rightNodes.reserve(nodes.capacity() / 2);
            std::thread right([&]() { buildRange(rightNodes, centers, mid, end, leafSize, spawnDepth - 1); });
            buildRange(nodes, centers, start, mid, leafSize, spawnDepth - 1);
            right.join();
            const std::uint32_t offset = static_cast<std::uint32_t>(nodes.size());
            for (Node& node : rightNodes) {
                if (node.count == 0) node.right += offset;
            }
            nodes[index].right = offset;
            nodes.insert(nodes.end(), rightNodes.begin(), rightNodes.end());
            return index;
        }
        buildRange(nodes, centers, start, mid, leafSize, 0);
        const std::uint32_t right = buildRange(nodes, centers, mid, end, leafSize, 0);
        nodes[index].right = right;
        return index;
    }

    std::vector<Node> m_nodes;
    std::vector<std::uint32_t> m_order;
    std::vector<Vec3> m_lo, m_hi;  // solo durante la construccion
};

}  // namespace stp
