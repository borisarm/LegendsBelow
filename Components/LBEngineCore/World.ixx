// World.ixx - The walkable world of a floor: collision, sight lines, and paths on its cell grid
export module LB.Engine:World;

import std;
import LB.Dungeon;

export namespace LB::Engine {

    /// <summary>
    /// Continuous position in world tiles (tile (0, 0) covers [0, 1) x [0, 1))
    /// </summary>
    struct WorldPoint {
        float x{0.0f};
        float y{0.0f};
    };

    /// <summary>
    /// Straight-line distance between two ground points (tiles)
    /// </summary>
    [[nodiscard]] inline float Distance(WorldPoint a, WorldPoint b) noexcept {
        return std::hypot(b.x - a.x, b.y - a.y);
    }

    /// <summary>
    /// The ground direction a yaw faces (radians around the vertical axis; 0 faces +Z)
    /// </summary>
    [[nodiscard]] inline WorldPoint Forward(float yaw) noexcept {
        return { std::sin(yaw), std::cos(yaw) };
    }

    /// <summary>
    /// The part of the ground the camera can see, kept generous: a circle around its focus and,
    /// when the screen's corners come down to the floor, the ground they frame (the view frustum's
    /// footprint) widened by `padding`. What lies outside is not drawn (the default sees everything).
    /// </summary>
    struct ViewArea {
        WorldPoint center{};
        float radius{std::numeric_limits<float>::infinity()};
        std::array<WorldPoint, 4> corners{};   // the screen's corners on the floor, in order around it
        bool framed{false};                    // corners set
        float padding{0.0f};                   // tiles past the frame still drawn (tall walls, models' size)

        /// <summary>
        /// Is a point (with something `margin` tiles across around it) possibly in view?
        /// </summary>
        [[nodiscard]] bool Contains(WorldPoint p, float margin = 0.0f) const noexcept {
            const float dx = p.x - center.x;
            const float dy = p.y - center.y;
            const float reach = radius + margin;
            if (dx * dx + dy * dy > reach * reach) return false;
            if (!framed) return true;
            // Inside the frame, or no farther past any of its edges than the padding
            float turn = 0.0f;   // the corners' winding: positive counterclockwise
            for (std::size_t i = 0; i < corners.size(); ++i) {
                const auto& a = corners[i];
                const auto& b = corners[(i + 1) % corners.size()];
                turn += a.x * b.y - b.x * a.y;
            }
            const float side = turn >= 0.0f ? 1.0f : -1.0f;
            for (std::size_t i = 0; i < corners.size(); ++i) {
                const auto& a = corners[i];
                const auto& b = corners[(i + 1) % corners.size()];
                const float ex = b.x - a.x;
                const float ey = b.y - a.y;
                const float length = std::hypot(ex, ey);
                if (length < 1e-4f) continue;
                const float inward = side * (ex * (p.y - a.y) - ey * (p.x - a.x)) / length;   // distance inside this edge
                if (inward < -(padding + margin)) return false;
            }
            return true;
        }
    };

    /// <summary>
    /// A floor layout placed in the world. Each layout cell is CellTiles x CellTiles tiles (one
    /// KayKit wall segment long); floor cells are open, every other cell is solid. Moves slide
    /// along walls, and a flow field leads enemies around them.
    /// </summary>
    class WorldMap {
    public:
        static constexpr float CellTiles = 2.0f;
        static constexpr float HeadOnCosine = 0.95f;   // a step this straight into a prop goes around it
        static constexpr float HeadOnSine = 0.32f;

        WorldMap() = default;

        /// <summary>
        /// A layout whose cell (0, 0) starts at a world point (in tiles)
        /// </summary>
        WorldMap(Dungeon::FloorLayout layout, WorldPoint origin) : layout_(std::move(layout)), origin_(origin) {}

        /// <summary>
        /// The test arena: one room of 2 x halfWidth by 2 x halfHeight tiles centered on the origin
        /// (both whole numbers of cells)
        /// </summary>
        [[nodiscard]] static WorldMap Arena(float halfWidth, float halfHeight) {
            const auto cellsX = static_cast<std::int32_t>(std::lround(2.0f * halfWidth / CellTiles));
            const auto cellsY = static_cast<std::int32_t>(std::lround(2.0f * halfHeight / CellTiles));
            return WorldMap(Dungeon::FloorLayout::SingleRoom(cellsX, cellsY), { -halfWidth - CellTiles, -halfHeight - CellTiles });
        }

        [[nodiscard]] const Dungeon::FloorLayout& Layout() const noexcept { return layout_; }
        [[nodiscard]] WorldPoint Origin() const noexcept { return origin_; }
        [[nodiscard]] bool IsEmpty() const noexcept { return layout_.cells.empty(); }

        /// <summary>
        /// The cell under a world point (may be outside the layout)
        /// </summary>
        [[nodiscard]] std::pair<std::int32_t, std::int32_t> CellOf(WorldPoint p) const noexcept {
            return { static_cast<std::int32_t>(std::floor((p.x - origin_.x) / CellTiles)),
                     static_cast<std::int32_t>(std::floor((p.y - origin_.y) / CellTiles)) };
        }

        [[nodiscard]] WorldPoint CellCorner(std::int32_t x, std::int32_t y) const noexcept {
            return { origin_.x + static_cast<float>(x) * CellTiles, origin_.y + static_cast<float>(y) * CellTiles };
        }

        [[nodiscard]] WorldPoint CellCenter(std::int32_t x, std::int32_t y) const noexcept {
            const auto corner = CellCorner(x, y);
            return { corner.x + CellTiles * 0.5f, corner.y + CellTiles * 0.5f };
        }

        [[nodiscard]] bool IsOpen(WorldPoint p) const noexcept {
            const auto [x, y] = CellOf(p);
            return Walkable(x, y);
        }

        /// <summary>
        /// A floor cell closed off (a gate, a secret wall): solid to bodies, sight, and paths until opened
        /// </summary>
        void SetBlocked(std::int32_t x, std::int32_t y, bool blocked) {
            if (!layout_.InBounds(x, y)) return;
            if (blocked_.size() != layout_.cells.size()) blocked_.assign(layout_.cells.size(), 0);
            blocked_[Index(x, y)] = blocked ? 1 : 0;
        }
        void ClearBlocked() noexcept { blocked_.clear(); }
        [[nodiscard]] bool IsBlocked(std::int32_t x, std::int32_t y) const noexcept {
            return layout_.InBounds(x, y) && blocked_.size() == layout_.cells.size() && blocked_[Index(x, y)] != 0;
        }

        /// <summary>
        /// A floor cell that is not closed off
        /// </summary>
        [[nodiscard]] bool Walkable(std::int32_t x, std::int32_t y) const noexcept { return layout_.IsFloor(x, y) && !IsBlocked(x, y); }

        /// <summary>
        /// The room a point is in, or -1 (corridors, walls)
        /// </summary>
        [[nodiscard]] std::int32_t RoomAt(WorldPoint p) const noexcept {
            const auto [x, y] = CellOf(p);
            return layout_.IsFloor(x, y) ? layout_.RoomAt(x, y) : -1;
        }

        /// <summary>
        /// The world point at the middle of a room
        /// </summary>
        [[nodiscard]] WorldPoint RoomCenter(std::int32_t room) const noexcept {
            const auto& area = layout_.rooms[static_cast<std::size_t>(room)].area;
            const auto corner = CellCorner(area.x, area.y);
            return { corner.x + static_cast<float>(area.width) * CellTiles * 0.5f, corner.y + static_cast<float>(area.height) * CellTiles * 0.5f };
        }

        /// <summary>
        /// A round obstacle (a prop): bodies keep out of it; sight passes over it
        /// </summary>
        void AddObstacle(WorldPoint center, float radius) { obstacles_.push_back({ center, radius }); }
        void ClearObstacles() noexcept { obstacles_.clear(); }
        [[nodiscard]] std::size_t ObstacleCount() const noexcept { return obstacles_.size(); }

        /// <summary>
        /// Does a circle stand only on open cells, clear of the obstacles?
        /// </summary>
        [[nodiscard]] bool CircleFits(WorldPoint p, float radius) const noexcept {
            for (const auto& obstacle : obstacles_) {
                if (Distance(p, obstacle.center) < radius + obstacle.radius) return false;
            }
            const auto [x0, y0] = CellOf({ p.x - radius, p.y - radius });
            const auto [x1, y1] = CellOf({ p.x + radius, p.y + radius });
            for (std::int32_t y = y0; y <= y1; ++y) {
                for (std::int32_t x = x0; x <= x1; ++x) {
                    if (Walkable(x, y)) continue;
                    // Closest point of the solid cell to the circle's center
                    const auto corner = CellCorner(x, y);
                    const float cx = std::clamp(p.x, corner.x, corner.x + CellTiles);
                    const float cy = std::clamp(p.y, corner.y, corner.y + CellTiles);
                    if ((p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy) < radius * radius) return false;
                }
            }
            return true;
        }

        /// <summary>
        /// Move a circle by a step, sliding along walls: each axis moves on its own, as far as it
        /// can before touching a solid cell
        /// </summary>
        [[nodiscard]] WorldPoint Move(WorldPoint from, WorldPoint step, float radius) const noexcept {
            WorldPoint p = from;
            p.x = MoveAxis(p, step.x, radius, true);
            p.y = MoveAxis(p, step.y, radius, false);
            // Out of the obstacles it ran into (sliding around them); back where it was when that
            // would put it in a wall
            for (const auto& obstacle : obstacles_) {
                const float dx = p.x - obstacle.center.x;
                const float dy = p.y - obstacle.center.y;
                const float distance = std::hypot(dx, dy);
                const float minimum = radius + obstacle.radius;
                if (distance >= minimum) continue;
                const float nx = distance > 1e-4f ? dx / distance : 1.0f;
                const float ny = distance > 1e-4f ? dy / distance : 0.0f;
                // Head-on, the push out undoes the step and the body stands pinned (an enemy
                // against a pillar, for an hour): it goes around instead, turning along the edge
                // by the step's length, to the side the step leans to (the left when dead on),
                // or the other side when a wall is there
                const float length = std::hypot(step.x, step.y);
                const float along = length > 1e-6f ? (step.x * -ny + step.y * nx) / length : 1.0f;   // the step on the edge's tangent
                const float into = length > 1e-6f ? -(step.x * nx + step.y * ny) / length : 0.0f;     // and into the obstacle
                WorldPoint out{ obstacle.center.x + nx * minimum, obstacle.center.y + ny * minimum };
                if (into > HeadOnCosine && std::abs(along) < HeadOnSine) {
                    const float side = along < 0.0f ? -1.0f : 1.0f;
                    for (const float turn : { side, -side }) {
                        const float angle = turn * length / minimum;
                        const float c = std::cos(angle);
                        const float s = std::sin(angle);
                        const WorldPoint around{ obstacle.center.x + (nx * c - ny * s) * minimum, obstacle.center.y + (nx * s + ny * c) * minimum };
                        if (CircleFitsCells(around, radius)) {
                            out = around;
                            break;
                        }
                    }
                }
                p = CircleFitsCells(out, radius) ? out : from;
            }
            return p;
        }

        /// <summary>
        /// Is the straight line between two points open all the way? (sampled every quarter tile)
        /// </summary>
        [[nodiscard]] bool LineOfSight(WorldPoint a, WorldPoint b) const noexcept {
            const float length = std::hypot(b.x - a.x, b.y - a.y);
            const int samples = std::max(1, static_cast<int>(std::ceil(length / 0.25f)));
            for (int i = 0; i <= samples; ++i) {
                const float t = static_cast<float>(i) / static_cast<float>(samples);
                if (!IsOpen({ a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t })) return false;
            }
            return true;
        }

        /// <summary>
        /// Distances (in cell steps, diagonals included where both sides are open) from every open
        /// cell to the target's cell; -1 where the target cannot be reached
        /// </summary>
        void BuildFlowField(WorldPoint target) const {
            flow_.assign(layout_.cells.size(), -1);
            flowTarget_ = CellOf(target);
            const auto [tx, ty] = flowTarget_;
            if (!layout_.IsFloor(tx, ty)) return;

            std::vector<std::pair<std::int32_t, std::int32_t>> frontier{ { tx, ty } };
            flow_[Index(tx, ty)] = 0;
            for (std::size_t head = 0; head < frontier.size(); ++head) {
                const auto [x, y] = frontier[head];
                const auto distance = flow_[Index(x, y)];
                for (const auto& [dx, dy] : Neighbors) {
                    if (!Passable(x, y, dx, dy) || flow_[Index(x + dx, y + dy)] >= 0) continue;
                    flow_[Index(x + dx, y + dy)] = distance + 1;
                    frontier.emplace_back(x + dx, y + dy);
                }
            }
        }

        /// <summary>
        /// A walk from one point to another around the walls: the centers of the cells to pass
        /// through, ending at `to` itself (empty when `from` is already in its cell or no way
        /// leads there). Leaves the enemies' flow field alone.
        /// </summary>
        [[nodiscard]] std::vector<WorldPoint> FindPath(WorldPoint from, WorldPoint to) const {
            const auto [sx, sy] = CellOf(from);
            const auto [tx, ty] = CellOf(to);
            if (!layout_.IsFloor(sx, sy) || !layout_.IsFloor(tx, ty) || std::pair{ sx, sy } == std::pair{ tx, ty }) return {};
            // Breadth first from the start, remembering where each cell was reached from
            std::vector<std::int32_t> cameFrom(layout_.cells.size(), -1);
            const auto start = static_cast<std::int32_t>(Index(sx, sy));
            cameFrom[static_cast<std::size_t>(start)] = start;
            std::vector<std::pair<std::int32_t, std::int32_t>> frontier{ { sx, sy } };
            bool found = false;
            for (std::size_t head = 0; head < frontier.size() && !found; ++head) {
                const auto [x, y] = frontier[head];
                for (const auto& [dx, dy] : Neighbors) {
                    if (!Passable(x, y, dx, dy) || cameFrom[Index(x + dx, y + dy)] >= 0) continue;
                    cameFrom[Index(x + dx, y + dy)] = static_cast<std::int32_t>(Index(x, y));
                    frontier.emplace_back(x + dx, y + dy);
                    if (x + dx == tx && y + dy == ty) found = true;
                }
            }
            if (!found) return {};
            std::vector<WorldPoint> path{ to };
            for (auto cell = cameFrom[Index(tx, ty)]; cell != start; cell = cameFrom[static_cast<std::size_t>(cell)]) {
                path.push_back(CellCenter(cell % layout_.width, cell / layout_.width));
            }
            std::ranges::reverse(path);
            return path;
        }

        /// <summary>
        /// Where to head from a point to follow the flow field toward its target: the center of the
        /// neighboring cell closest to it (the target itself once in its cell); null without a path
        /// </summary>
        [[nodiscard]] std::optional<WorldPoint> NextWaypoint(WorldPoint from) const noexcept {
            const auto [x, y] = CellOf(from);
            if (!layout_.IsFloor(x, y) || flow_.size() != layout_.cells.size() || flow_[Index(x, y)] < 0) return std::nullopt;
            if (std::pair{ x, y } == flowTarget_) return std::nullopt;

            std::int32_t best = flow_[Index(x, y)];
            std::optional<WorldPoint> waypoint;
            for (const auto& [dx, dy] : Neighbors) {
                if (!Passable(x, y, dx, dy)) continue;
                const auto distance = flow_[Index(x + dx, y + dy)];
                if (distance >= 0 && distance < best) {
                    best = distance;
                    waypoint = CellCenter(x + dx, y + dy);
                }
            }
            return waypoint;
        }

        /// <summary>
        /// A random point in a room, a margin (tiles) away from its walls
        /// </summary>
        template<typename Random>
        [[nodiscard]] WorldPoint RandomPointInRoom(std::int32_t room, float margin, Random& rng) const {
            const auto& area = layout_.rooms[static_cast<std::size_t>(room)].area;
            const auto corner = CellCorner(area.x, area.y);
            const float width = static_cast<float>(area.width) * CellTiles;
            const float height = static_cast<float>(area.height) * CellTiles;
            const float mx = std::min(margin, width * 0.5f);
            const float my = std::min(margin, height * 0.5f);
            std::uniform_real_distribution<float> x(corner.x + mx, corner.x + width - mx);
            std::uniform_real_distribution<float> y(corner.y + my, corner.y + height - my);
            return { x(rng), y(rng) };
        }

    private:
        // The coordinate a circle reaches moving `delta` along one axis: the target, or the first
        // contact with a solid cell in the way (its face, or its corner where the circle only
        // grazes it)
        struct Obstacle {
            WorldPoint center{};
            float radius{0.5f};
        };

        // Does a circle stand only on open cells (obstacles aside)?
        [[nodiscard]] bool CircleFitsCells(WorldPoint p, float radius) const noexcept {
            const auto [x0, y0] = CellOf({ p.x - radius, p.y - radius });
            const auto [x1, y1] = CellOf({ p.x + radius, p.y + radius });
            for (std::int32_t y = y0; y <= y1; ++y) {
                for (std::int32_t x = x0; x <= x1; ++x) {
                    if (Walkable(x, y)) continue;
                    const auto corner = CellCorner(x, y);
                    const float cx = std::clamp(p.x, corner.x, corner.x + CellTiles);
                    const float cy = std::clamp(p.y, corner.y, corner.y + CellTiles);
                    if ((p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy) < radius * radius) return false;
                }
            }
            return true;
        }

        [[nodiscard]] float MoveAxis(WorldPoint p, float delta, float radius, bool alongX) const noexcept {
            const float start = alongX ? p.x : p.y;
            const float other = alongX ? p.y : p.x;
            if (delta == 0.0f) return start;
            const float target = start + delta;

            // Cells the circle sweeps over
            const float lo = std::min(start, target) - radius;
            const float hi = std::max(start, target) + radius;
            const WorldPoint a = alongX ? WorldPoint{ lo, other - radius } : WorldPoint{ other - radius, lo };
            const WorldPoint b = alongX ? WorldPoint{ hi, other + radius } : WorldPoint{ other + radius, hi };
            const auto [x0, y0] = CellOf(a);
            const auto [x1, y1] = CellOf(b);

            float reached = target;
            for (std::int32_t y = y0; y <= y1; ++y) {
                for (std::int32_t x = x0; x <= x1; ++x) {
                    if (Walkable(x, y)) continue;
                    const auto corner = CellCorner(x, y);
                    const float cellLo = alongX ? corner.x : corner.y;
                    const float cellHi = cellLo + CellTiles;
                    const float sideLo = alongX ? corner.y : corner.x;
                    const float sideHi = sideLo + CellTiles;

                    // How far the circle's center is from the cell across the motion
                    const float across = other < sideLo ? sideLo - other : other > sideHi ? other - sideHi : 0.0f;
                    if (across >= radius) continue;
                    const float reach = std::sqrt(radius * radius - across * across);
                    if (delta > 0.0f && cellLo >= start) reached = std::min(reached, cellLo - reach);
                    if (delta < 0.0f && cellHi <= start) reached = std::max(reached, cellHi + reach);
                }
            }
            // Never backwards (already touching)
            return delta > 0.0f ? std::max(start, reached) : std::min(start, reached);
        }

        static constexpr std::array<std::pair<std::int32_t, std::int32_t>, 8> Neighbors{ {
            { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { 1, -1 }, { -1, 1 }, { -1, -1 } } };

        [[nodiscard]] std::size_t Index(std::int32_t x, std::int32_t y) const noexcept {
            return static_cast<std::size_t>(y * layout_.width + x);
        }

        // A diagonal step only where both cells beside it are open (no cutting wall corners)
        [[nodiscard]] bool Passable(std::int32_t x, std::int32_t y, std::int32_t dx, std::int32_t dy) const noexcept {
            if (!Walkable(x + dx, y + dy)) return false;
            return dx == 0 || dy == 0 || (Walkable(x + dx, y) && Walkable(x, y + dy));
        }

        Dungeon::FloorLayout layout_;
        std::vector<Obstacle> obstacles_;
        std::vector<std::uint8_t> blocked_;   // per cell, 1: closed off (empty: none)
        WorldPoint origin_{};
        // Last flow field (a cache: rebuilt when enemies need a path)
        mutable std::vector<std::int32_t> flow_;
        mutable std::pair<std::int32_t, std::int32_t> flowTarget_{ -1, -1 };
    };

} // namespace LB::Engine
