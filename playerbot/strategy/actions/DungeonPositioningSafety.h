#pragma once

#include <algorithm>
#include <cmath>

// Pure geometry used by the dungeon positioning safety check. Keeping this
// independent of game objects also makes the safety rules easy to test.
namespace ai
{
    namespace DungeonPositioningSafety
    {
        struct Point
        {
            float x, y, z;
        };

        inline Point Subtract(Point a, Point b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
        inline float Dot(Point a, Point b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
        inline Point Along(Point a, Point b, float t)
        {
            return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
        }

        // 'escaping' is per danger and is only set if we START inside a
        // visible envelope. It permits movement directly out of that envelope,
        // but never returning into it or getting nearer to its centre.
        template<class Visible>
        bool SegmentUnsafe(Point a, Point b, Point centre, float radius, bool& escaping, Visible visible)
        {
            const Point delta = Subtract(b, a);
            const Point fromCentre = Subtract(a, centre);
            const float lengthSq = Dot(delta, delta);
            const float radiusSq = radius * radius;
            const float t = lengthSq > 0.0f
                ? std::max(0.0f, std::min(1.0f, -Dot(fromCentre, delta) / lengthSq))
                : 0.0f;
            const Point closest = Along(a, b, t);
            const Point offset = Subtract(closest, centre);
            if (Dot(offset, offset) > radiusSq)
            {
                escaping = false;
                return false;
            }

            if (escaping && Dot(fromCentre, fromCentre) <= radiusSq && Dot(fromCentre, delta) >= 0.0f)
            {
                const Point endOffset = Subtract(b, centre);
                if (Dot(endOffset, endOffset) > radiusSq || !visible(b))
                    escaping = false;
                return false;
            }
            escaping = false;

            // Test the analytical nearest point (even on a long segment), plus
            // evenly spaced points for LOS that may change along the segment.
            if (visible(closest))
                return true;
            const unsigned steps = std::max(1u, static_cast<unsigned>(std::ceil(std::sqrt(lengthSq))));
            for (unsigned i = 0; i <= steps; ++i)
            {
                const Point p = Along(a, b, float(i) / steps);
                const Point d = Subtract(p, centre);
                if (Dot(d, d) <= radiusSq && visible(p))
                    return true;
            }
            return false;
        }
    }
}
