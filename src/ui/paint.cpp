#include "paint.hpp"
#include "../runtime.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numbers>

namespace maindo
{
namespace
{
// SDL_Vertex uses eight floats, even with no texture. The SDL binding owns
// the scratch memory and only submits the number of vertices returned here.
struct Point { float x, y; };
struct Vertex
{
    Point position;
    std::array<float, 4> color;
    Point texcoord{};
};
static_assert(sizeof(Vertex) == 8 * sizeof(float));

constexpr std::size_t segments = 12;
constexpr std::size_t points = 4 * (segments + 1);

struct Rectangle
{
    float x, y, width, height;
};

std::array<Point, points> contour(Rectangle box, const std::array<float, 4> &radii)
{
    const auto [x, y, w, h] = box;
    const auto [tl, tr, br, bl] = radii;
    const std::array<Point, 4> centers{{
        {x + tl, y + tl}, {x + w - tr, y + tr},
        {x + w - br, y + h - br}, {x + bl, y + h - bl}
    }};
    std::array<Point, points> outline;
    std::size_t index = 0;
    for (std::size_t corner = 0; corner < centers.size(); ++corner)
        for (std::size_t segment = 0; segment <= segments; ++segment)
        {
            const auto angle = (static_cast<float>(corner) - 2 +
                                static_cast<float>(segment) / segments) *
                std::numbers::pi_v<float> / 2;
            outline[index++] = {centers[corner].x + radii[corner] * std::cos(angle),
                                centers[corner].y + radii[corner] * std::sin(angle)};
        }
    return outline;
}
}

Object rounded_rectangle_mesh(const Object &address, const List &geometry, const List &color)
{
    const auto *memory = address.get_if<Int>();
    if (!memory || !memory->value || geometry.items.size() != 8 || (color.items.size() != 4 && color.items.size() != 8))
        throw std::runtime_error("invalid rounded rectangle mesh");
    const auto value = [](const auto &list, std::size_t index) {
        const auto coordinate = static_cast<float>(as_real(list.items[index]));
        if (!std::isfinite(coordinate)) throw std::runtime_error("invalid rounded rectangle coordinate");
        return coordinate;
    };
    const Rectangle box{value(geometry, 0), value(geometry, 1), value(geometry, 2), value(geometry, 3)};
    if (box.width <= 0 || box.height <= 0) return Int{0};

    std::array<float, 4> ink, end;
    std::array<float, 4> inner_radii, outer_radii;
    const float limit = std::min(box.width, box.height) / 2;
    const float feather = std::min(0.7f, limit / 2);
    for (std::size_t i = 0; i < ink.size(); ++i)
    {
        ink[i] = std::clamp(value(color, i), 0.0f, 1.0f);
        end[i] = color.items.size() == 8 ? std::clamp(value(color, i + 4), 0.0f, 1.0f) : ink[i];
        const float radius = std::clamp(value(geometry, i + 4), 0.0f, limit);
        inner_radii[i] = std::max(0.0f, radius - feather);
        outer_radii[i] = radius + feather;
    }
    const auto vertex_at = [&](Point point, bool feathered = false) {
        auto rgba = ink;
        const auto t = std::clamp((point.x - box.x) / box.width, 0.0f, 1.0f);
        for (std::size_t i = 0; i < rgba.size(); ++i)
            rgba[i] = std::lerp(ink[i], end[i], t);
        if (feathered) rgba[3] = 0;
        return Vertex{point, rgba};
    };
    const auto inner = contour({box.x + feather, box.y + feather,
                                box.width - 2 * feather, box.height - 2 * feather}, inner_radii);
    const auto outer = contour({box.x - feather, box.y - feather,
                                box.width + 2 * feather, box.height + 2 * feather}, outer_radii);
    const auto center = vertex_at({box.x + box.width / 2, box.y + box.height / 2});
    std::array<Vertex, points * 9> vertices;
    std::size_t index = 0;
    for (std::size_t i = 0; i < points; ++i)
    {
        const auto j = (i + 1) % points;
        const auto a = vertex_at(inner[i]), b = vertex_at(inner[j]);
        const auto c = vertex_at(outer[i], true), d = vertex_at(outer[j], true);
        for (const auto vertex : {center, a, b, a, c, d, a, d, b})
            vertices[index++] = vertex;
    }
    static_assert(sizeof(vertices) <= 16384);
    std::memcpy(reinterpret_cast<void *>(static_cast<std::uintptr_t>(memory->value)),
                vertices.data(), sizeof(vertices));
    return Int{static_cast<std::int64_t>(vertices.size())};
}
}
