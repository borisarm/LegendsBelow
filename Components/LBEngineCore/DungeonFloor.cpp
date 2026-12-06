// DungeonFloor.cpp - LB.Engine implementation unit: generated dungeon floors (GameEngine members
// declared in GameEngine.ixx). A floor is a DungeonService layout placed in the world; walking into
// a room raises its enemies, treasure rooms hold a chest, and the exit room's trapdoor leads down
// once the room is cleared.
module LB.Engine;

import std;
import LB.Core;
import LB.Content;
import LB.Dungeon;
import LB.DungeonService;
import LB.CharacterService;
import LB.PersistenceSystem;
import LB.RenderingSystem;

namespace LB::Engine {

    namespace {
        using LB::Dungeon::RoomType;

        // Floors grow with depth: a longer critical path, more side rooms
        Dungeon::FloorGenerationParams ParamsFor(std::int32_t depth) {
            Dungeon::FloorGenerationParams params{};
            params.criticalPathRooms = std::min(4 + depth, 9);
            params.branchChance = 0.5f;
            params.maxBranchLength = 2;
            params.puzzleWeight = depth >= 2 ? 2 : 0;   // candle puzzles from the second floor
            return params;
        }

        // Each floor of a run has its own layout, the same for the same run seed
        std::uint32_t FloorSeed(std::uint32_t runSeed, std::int32_t depth) {
            std::uint64_t mixed = (static_cast<std::uint64_t>(runSeed) << 32) ^ static_cast<std::uint64_t>(depth) * 0x9E3779B97F4A7C15ull;
            mixed ^= mixed >> 29;
            mixed *= 0xBF58476D1CE4E5B9ull;
            mixed ^= mixed >> 32;
            return static_cast<std::uint32_t>(mixed);
        }

        // Rooms without a fight are cleared as soon as the player walks in
        bool HasFight(RoomType type) {
            return type == RoomType::Combat || type == RoomType::Elite || type == RoomType::Exit;
        }

        std::string JoinIndices(const std::vector<std::int32_t>& indices) {
            std::string text;
            for (const auto index : indices) text += std::format("{};", index);
            return text;
        }

        std::vector<std::int32_t> ParseIndices(const std::string& text) {
            std::vector<std::int32_t> indices;
            std::int32_t value = 0;
            std::size_t start = 0;
            while (start < text.size()) {
                const auto end = text.find(';', start);
                const auto part = std::string_view(text).substr(start, end == std::string::npos ? std::string::npos : end - start);
                const auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), value);
                if (ec == std::errc{} && ptr == part.data() + part.size()) indices.push_back(value);
                if (end == std::string::npos) break;
                start = end + 1;
            }
            return indices;
        }

        // "a;b;" -> { "a", "b" }
        std::vector<std::string> SplitKeys(const std::string& text) {
            std::vector<std::string> keys;
            std::size_t start = 0;
            while (start < text.size()) {
                const auto end = text.find(';', start);
                keys.push_back(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
                if (end == std::string::npos) break;
                start = end + 1;
            }
            return keys;
        }
    }

    void GameEngine::StartFloor(std::int32_t depth) {
        session_->depth = depth;
        session_->iceWalls.clear();
        session_->revealSeconds = 0.0f;
        session_->world = WorldMap(depth == FinalDepth ? Services::Dungeon::DungeonService::FinalFloor()
                                                       : dungeonService_.GenerateFloor(ParamsFor(depth), FloorSeed(session_->baseSeed, depth)), {});
        const auto& layout = session_->world.Layout();

        session_->rooms.assign(layout.rooms.size(), {});
        auto& entrance = session_->rooms[static_cast<std::size_t>(layout.entranceRoom)];
        entrance.triggered = true;
        entrance.cleared = true;

        session_->encounter.Reset();
        // The cycle's veterans, and its mutators on top
        std::int32_t attack = NewGamePlusAttackBonus * session_->cycle;
        std::int32_t armour = NewGamePlusArmorClass * session_->cycle;
        float hitPoints = NewGamePlusHitPoints * static_cast<float>(session_->cycle);
        std::int32_t damage = 0;
        float lifeSteal = 0.0f;
        for (const auto* mutator : GetMutators()) {
            attack += mutator->enemyAttackBonus;
            armour += mutator->enemyArmorClass;
            hitPoints += mutator->enemyHitPoints;
            damage += mutator->enemyDamageBonus;
            lifeSteal += mutator->enemyLifeSteal;
        }
        session_->encounter.SetVeterans(attack, armour, hitPoints, damage, std::min(lifeSteal, 1.0f));
        session_->groundItems.clear();

        // A resting place: every room is quiet; the merchant and the shrine stand in the entrance
        session_->restFloor = IsRestDepth(depth);
        session_->merchant.reset();
        session_->shrine.reset();
        session_->shrineUsed = false;
        session_->stock.clear();
        session_->trade.Close();
        if (session_->restFloor) {
            for (auto& room : session_->rooms) {
                room.triggered = true;
                room.cleared = true;
            }
            const auto center = session_->world.RoomCenter(layout.entranceRoom);
            const auto spot = [&](float dx) {
                const WorldPoint at{ center.x + dx, center.y - 1.2f };
                return session_->world.CircleFits(at, 0.5f) ? at : WorldPoint{ center.x + dx, center.y };
            };
            session_->merchant = spot(1.6f);
            session_->shrine = spot(-1.6f);
            StockMerchant();
        }
        if (session_->playerId) {
            session_->playerPosition = session_->world.RoomCenter(layout.entranceRoom);
            session_->characterService.PlaceCharacter(*session_->playerId, ToTile(session_->playerPosition));
            session_->camera.SnapTo({ session_->playerPosition.x, session_->playerPosition.y });
        }
        session_->allies.PlaceAround(session_->world, session_->playerPosition, true);   // the companions come along (on their feet)
        session_->stats.deepest = std::max(session_->stats.deepest, depth);
        if (session_->playing && depth > legacy_.deepest) {
            auto next = legacy_;
            next.deepest = depth;
            UpdateLegacy(next);
        }
        // Gates, secret walls, and puzzles first (traps keep off their cells); then the tier's look,
        // props in the rooms, traps in the corridors (the same for the same floor)
        session_->features.Build(session_->world, depth, FloorSeed(session_->baseSeed, depth) ^ 0xFEA7u, session_->restFloor);
        // A treasure room's gold lies about its chest
        if (!session_->restFloor) {
            for (std::size_t i = 0; i < layout.rooms.size(); ++i) {
                if (layout.rooms[i].type != RoomType::Treasure) continue;
                const auto center = session_->world.RoomCenter(static_cast<std::int32_t>(i));
                const auto piles = session_->features.IsGuarded(static_cast<std::int32_t>(i)) ? 4 : 2;
                for (std::int32_t pile = 0; pile < piles; ++pile) {
                    const float angle = 0.7f + static_cast<float>(pile) * 1.9f;
                    GroundItem gold{};
                    gold.id = session_->nextGroundItemId++;
                    gold.quantity = session_->lootRoller.RollDice(LB::Dice{ 2, 6, 2 + ChallengeDepth() });
                    gold.position = { center.x + std::cos(angle) * 1.4f, center.y + std::sin(angle) * 1.4f };
                    if (session_->world.CircleFits(gold.position, 0.2f)) session_->groundItems.push_back(gold);
                }
            }
        }
        session_->decor.Build(session_->world, depth, FloorSeed(session_->baseSeed, depth) ^ 0x5EEDu, session_->restFloor);
        SetUpObjective(depth);
        PlaceLoreBook(depth);
        if (session_->restFloor && !session_->bounty.Active()) PostBounty(depth);
        if (assets_.models.loaded) {
            const auto& theme = ThemeForDepth(depth);
            session_->walls.Build(session_->world, renderingSystem_, ModelOf(theme.wall) != Systems::Rendering::InvalidModelId ? ModelOf(theme.wall) : assets_.models.wall,
                                  assets_.models.corner, ModelScale);
        }
        session_->torches.Build(session_->world, session_->walls);
        session_->effects.Clear();
        session_->minimap.Reset(session_->world);
        session_->minimap.Reveal(session_->world, session_->playerPosition);
    }

    void GameEngine::DescendAgain() {
        if (!session_->dungeonMode || !session_->playerId) return;
        ++session_->cycle;
        session_->portal.reset();
        session_->baseSeed = FloorSeed(session_->baseSeed, 1000 + session_->cycle);   // a new Below: other floors
        ChooseMutators();
        session_->bounty = {};
        session_->onWayUp = false;
        PlaySound(GameSound::Descend);
        StartFloor(1);
        session_->characterService.RestCharacter(*session_->playerId);
        session_->allies.RestoreAll();
        session_->combatText.Clear();
        std::vector<std::string> lines{ "Enemies are tougher, and their finds richer" };
        const auto mutators = GetMutators();
        if (!mutators.empty()) lines.push_back(std::format("{}: {}", mutators.back()->name, mutators.back()->description));
        session_->fanfare.ShowFirst(FanfareCard{ "THE BELOW STIRS", std::format("New Game+{}: the depths grow stronger", session_->cycle),
                                                 std::move(lines), { 0.85f, 0.35f, 0.30f } });
        AutoSave();
    }

    std::string GameEngine::MutatorNames(const std::vector<const Content::MutatorDefinition*>& mutators, std::string_view separator) {
        std::string names;
        for (const auto* mutator : mutators) names += (names.empty() ? std::string{} : std::string(separator)) + mutator->name;
        return names;
    }

    std::vector<const Content::MutatorDefinition*> GameEngine::GetMutators() const {
        std::vector<const Content::MutatorDefinition*> mutators;
        for (const auto& key : session_->mutators) {
            if (const auto* mutator = content_->FindMutator(key)) mutators.push_back(mutator);
        }
        return mutators;
    }

    // One mutator a cycle: the list is topped up from the run's seed with those not drawn yet
    // (once every one is in, no more), and cut back to the cycle when there are more
    void GameEngine::ChooseMutators() {
        auto& keys = session_->mutators;
        if (keys.size() > static_cast<std::size_t>(session_->cycle)) keys.resize(static_cast<std::size_t>(session_->cycle));
        while (keys.size() < static_cast<std::size_t>(session_->cycle)) {
            std::vector<const Content::MutatorDefinition*> left;
            for (const auto& mutator : content_->GetMutators()) {
                if (std::ranges::find(keys, mutator.key) == keys.end()) left.push_back(&mutator);
            }
            if (left.empty()) break;
            keys.push_back(left[FloorSeed(session_->baseSeed, 2000 + static_cast<std::int32_t>(keys.size())) % left.size()]->key);
        }
    }

    void GameEngine::Descend() {
        if (!session_->dungeonMode || !session_->playerId) return;
        if (session_->portal && session_->restFloor) {
            ReturnThroughPortal();   // the floors between are behind the hero: the way down is the way back
            return;
        }
        PlaySound(GameSound::Descend);
        StartFloor(session_->depth + 1);
        session_->characterService.RestCharacter(*session_->playerId);   // a breather on the stairs down
        session_->combatText.Clear();
        AutoSave();   // each floor reached is kept
    }

    // Walking into a room for the first time raises its enemies (scaled by depth); a room is
    // cleared once all of them are dead
    void GameEngine::UpdateRooms() {
        const auto& layout = session_->world.Layout();
        const auto here = session_->world.RoomAt(session_->playerPosition);
        if (here >= 0 && IsPlayerAlive() && !session_->rooms[static_cast<std::size_t>(here)].triggered) {
            auto& room = session_->rooms[static_cast<std::size_t>(here)];
            room.triggered = true;
            const auto type = layout.rooms[static_cast<std::size_t>(here)].type;
            const auto& roster = RosterForDepth(session_->depth);
            const auto* light = content_->FindEnemy(roster.light);
            const auto* heavy = content_->FindEnemy(roster.heavy);
            const auto* ranged = content_->FindEnemy(roster.ranged);
            const auto* caster = content_->FindEnemy(roster.caster);
            const auto* brute = content_->FindEnemy(roster.brute);
            const auto* boss = content_->FindEnemy(BossForDepth(session_->depth));
            std::int32_t extra = 0;   // a New Game+ mutator's (Teeming)
            for (const auto* mutator : GetMutators()) extra += mutator->extraEnemies;
            const auto raise = [&](const Content::EnemyDefinition* kind, std::int32_t count) {
                if (!kind || count <= 0) return;
                for (const auto id : session_->encounter.SpawnInRoom(*kind, count, here, session_->playerPosition, ChallengeDepth())) room.enemies.push_back(id);
            };
            switch (type) {
            case RoomType::Combat:
                // A room grows by tiers (each tier's inhabitants are stronger already): two light
                // ones in the first, three in the second, four after; a second heavy one and a
                // second shooter from the sixth floor
                raise(light, std::min(2 + (session_->depth - 1) / BossFloorInterval, 4));
                raise(heavy, session_->depth >= 2 ? std::min(1 + session_->depth / 6, 2) : 0);
                raise(ranged, session_->depth >= 2 ? std::min(1 + session_->depth / 6, 2) : 0);   // shooters from the second floor
                raise(caster, session_->depth >= 3 ? 1 : 0);                                       // casters from the third
                raise(brute, session_->depth >= 5 ? 1 : 0);
                raise(light, extra);
                break;
            case RoomType::Elite:
                raise(heavy, session_->depth >= 2 ? 2 : 1);
                raise(light, 1 + session_->depth / 3);
                raise(ranged, 1);
                raise(caster, session_->depth >= 3 ? 1 : 0);
                raise(brute, session_->depth >= 3 ? 1 : 0);
                raise(light, extra);
                break;
            case RoomType::Exit:
                // The final floor: the last boss alone in its hall (its echoes come later); the end
                // of a tier: the boss guards the way down (it opens when the room is clear)
                if (session_->depth == FinalDepth && boss) {
                    raise(boss, 1);
                }
                else if (session_->depth % BossFloorInterval == 0 && boss) {
                    raise(boss, 1);
                    raise(light, 2);
                }
                else {
                    raise(light, 2);
                    raise(heavy, 1);
                }
                break;
            default:
                break;
            }
            // The floor's champion leads this room: the strongest of its enemies takes the name
            auto& objective = session_->objective;
            if (objective.kind == ObjectiveKind::SlayChampion && objective.room == here && !objective.champion && !objective.done) {
                const Enemy* strongest = nullptr;
                for (const auto id : room.enemies) {
                    const auto* enemy = session_->encounter.FindEnemy(id);
                    if (enemy && !enemy->definition->boss && (!strongest || enemy->maxHitPoints > strongest->maxHitPoints)) strongest = enemy;
                }
                if (strongest) {
                    const auto& settings = content_->GetObjectives();
                    const auto id = strongest->id;
                    session_->encounter.Promote(id, objective.name, settings.championHitPointsMultiplier, settings.championDamageBonus,
                                                settings.championExperienceMultiplier);
                    objective.champion = id;
                    const auto* champion = session_->encounter.FindEnemy(id);
                    session_->combatText.Add(objective.name, { champion->position.x, 2.2f, champion->position.y }, { 0.95f, 0.75f, 0.30f, 1.0f }, 3.0f);
                }
            }
            if (!HasFight(type) || room.enemies.empty()) room.cleared = true;
        }

        for (auto& room : session_->rooms) {
            if (!room.triggered || room.cleared) continue;
            room.cleared = std::ranges::all_of(room.enemies, [this](std::uint32_t id) {
                const auto* enemy = session_->encounter.FindEnemy(id);
                return !enemy || enemy->IsDead();
            });
        }
    }

    // Chests open when the player steps up to them; the trapdoor of a cleared exit room leads down
    // Spikes rising (heard nearby) and striking the player on their cell: 1d6 + half the depth,
    // piercing, through armour; Featherfall floats over them (a status that ignoresTraps)
    void GameEngine::UpdateTraps() {
        std::vector<std::pair<std::uint32_t, WorldPoint>> allies;
        for (const auto& ally : session_->allies.Allies()) {
            if (!ally.IsDown() && !ally.statuses.IgnoresTraps()) allies.emplace_back(ally.id, ally.position);
        }
        const bool exposed = IsPlayerAlive() && !session_->playerStatuses.IgnoresTraps();
        const auto step = session_->decor.UpdateTraps(session_->gameTimeSeconds, session_->playerPosition, PlayerRadius, exposed, allies);
        for (const auto at : step.rose) PlaySound(GameSound::Spikes, at);
        for (const auto id : step.othersStruck) {
            if (const auto* ally = session_->allies.Find(id)) {
                const auto raw = session_->lootRoller.RollDice(LB::Dice{ 1, 6, ChallengeDepth() / 2 });
                session_->allies.Damage(id, Services::Combat::CombatService::ResolveSpellHit(raw, LB::Combat::DamageType::Piercing, ally->Defense()).finalDamage);
            }
        }
        if (!step.playerStruck) return;
        const auto damage = session_->lootRoller.RollDice(LB::Dice{ 1, 6, ChallengeDepth() / 2 });
        CombatEvent event{ CombatEventKind::EnemyAttack, 0, Services::Combat::CombatService::ResolveSpellHit(damage, LB::Combat::DamageType::Piercing, GetPlayerDefense()), false };
        event.result.finalDamage = session_->playerStatuses.Taken(event.result.finalDamage);
        session_->characterService.DamageCharacter(*session_->playerId, event.result.finalDamage);
        session_->playerCombat.hitFlashSeconds = Encounter::HitFlashSeconds;
        InterruptCast(event.result.finalDamage);
        session_->combatEvents.push_back(event);
        if (!IsPlayerAlive()) {
            session_->playerCombat.swinging = false;
            session_->playerCombat.deadSeconds = 0.0f;
            CancelCast();
        }
    }

    void GameEngine::UpdateFloorInteractions() {
        if (!IsPlayerAlive()) return;
        UpdateTraps();

        // The shrine restores health and mana and lifts every status, once a floor
        if (session_->shrine && !session_->shrineUsed && Encounter::Distance(*session_->shrine, session_->playerPosition) <= InteractRadius) {
            session_->shrineUsed = true;
            session_->allies.RestoreAll();
            session_->characterService.RestCharacter(*session_->playerId);
            session_->playerStatuses.Clear();
            session_->combatText.Add("BLESSED", { session_->playerPosition.x, PlayerTop(), session_->playerPosition.y }, { 0.95f, 0.85f, 0.45f, 1.0f }, 3.0f);
            EmitLevelUpEffect();
            PlaySound(GameSound::LevelUp, *session_->shrine);
        }
        const auto& layout = session_->world.Layout();
        UpdateFeatures();
        UpdateObjective();
        if (session_->book && Distance(session_->book->at, session_->playerPosition) <= LoreReach
            && inputSystem_.IsActionTriggered(std::string(InteractAction))) {
            ReadLoreBook();
        }
        for (std::size_t i = 0; i < layout.rooms.size(); ++i) {
            const auto type = layout.rooms[i].type;
            const auto room = static_cast<std::int32_t>(i);
            if ((type != RoomType::Treasure && type != RoomType::Puzzle) || session_->rooms[i].chestOpened || !session_->features.ChestReady(room)) continue;
            const auto chest = session_->world.RoomCenter(room);
            if (Encounter::Distance(chest, session_->playerPosition) <= InteractRadius) {
                session_->rooms[i].chestOpened = true;
                session_->rooms[i].chestOpenedAt = session_->gameTimeSeconds;
                EmitChestEffect(chest);
                PlaySound(GameSound::ChestOpen, chest);
                // A greater chest behind a gate or a puzzle: more finds, and rarer
                if (session_->features.IsGuarded(room)) DropLoot(ChestLootTable, chest, GreaterChestRolls, GreaterChestDepthBonus);
                else DropLoot(ChestLootTable, chest);
            }
        }

        const auto exit = static_cast<std::size_t>(layout.exitRoom);
        if (IsFinalFloor()) {
            // The way up: stepping into it (not standing in it) opens the victory page
            const bool inside = IsWayUpOpen() && Encounter::Distance(GetWayUp(), session_->playerPosition) <= WayUpRadius;
            if (inside && !session_->onWayUp) {
                PlaySound(GameSound::ScreenOpen, session_->playerPosition);
                OpenMenu(MenuPage::Victory);
            }
            session_->onWayUp = inside;
            return;
        }
        if (session_->rooms[exit].cleared && Encounter::Distance(session_->world.RoomCenter(layout.exitRoom), session_->playerPosition) <= InteractRadius * 0.7f) {
            Descend();
        }
    }

    bool GameEngine::IsWayUpOpen() const {
        if (!IsFinalFloor()) return false;
        const auto exit = static_cast<std::size_t>(session_->world.Layout().exitRoom);
        return exit < session_->rooms.size() && session_->rooms[exit].triggered && session_->rooms[exit].cleared;
    }

    void GameEngine::DrawFloorProps(const Systems::Rendering::Color& tint) {
        if (!session_->dungeonMode) return;
        const auto& layout = session_->world.Layout();
        const auto draw = [&](std::string_view file, WorldPoint at, Systems::Rendering::Color color) {
            if (assets_.models.loaded) {
                renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(file), { at.x, 0.0f, at.y }, 0.0f, ModelScale, tint });
                return;
            }
            Systems::Rendering::MeshRenderData mesh{};
            mesh.shape = Systems::Rendering::MeshShape::Box;
            mesh.position = { at.x, 0.2f, at.y };
            mesh.size = { 0.7f, 0.4f, 0.5f };
            mesh.color = color;
            renderingSystem_.DrawMesh(mesh);
        };

        for (std::size_t i = 0; i < layout.rooms.size(); ++i) {
            const auto type = layout.rooms[i].type;
            if (type != RoomType::Treasure && type != RoomType::Puzzle) continue;
            const bool greater = session_->features.IsGuarded(static_cast<std::int32_t>(i));
            const auto at = session_->world.RoomCenter(static_cast<std::int32_t>(i));
            // A greater chest keeps its shape: its lid (a part of its own, hinged at the back)
            // swings open, easing out
            if (greater && session_->rooms[i].chestOpened && assets_.models.loaded) {
                const auto& room = session_->rooms[i];
                const float t = room.chestOpenedAt <= 0.0 ? 1.0f
                    : std::clamp(static_cast<float>(session_->gameTimeSeconds - room.chestOpenedAt) / LidSwingSeconds, 0.0f, 1.0f);
                const float eased = 1.0f - (1.0f - t) * (1.0f - t);
                Systems::Rendering::ModelRenderData chest{ ModelOf(GreaterChestModel), { at.x, 0.0f, at.y }, 0.0f, ModelScale, tint };
                if (const auto* model = renderingSystem_.GetModel(chest.model)) {
                    const auto lid = std::ranges::find(model->parts, GreaterChestLid, &Systems::Rendering::ModelPart::name);
                    if (lid != model->parts.end()) {
                        chest.partPoses.push_back({ static_cast<std::uint32_t>(lid - model->parts.begin()), Systems::Rendering::Matrix4::RotationX(-LidOpenRadians * eased) });
                    }
                }
                renderingSystem_.DrawModel(chest);
                continue;
            }
            draw(session_->rooms[i].chestOpened ? OpenChestModel : greater ? GreaterChestModel : ChestModel, at, { 0.35f, 0.20f, 0.08f, 1.0f });
        }
        DrawFeatures(tint);
        DrawObjective(tint);
        if (session_->book && assets_.models.loaded && GetViewArea().Contains(session_->book->at, 1.0f)) {
            const auto& book = *session_->book;
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(LoreBookModel), { book.at.x, 0.0f, book.at.y }, 0.6f, ModelScale * 2.0f, tint });
            if (!book.read) {   // unread: a pale glow
                renderingSystem_.DrawParticle(Systems::Rendering::ParticleRenderData{ { book.at.x, 0.3f, book.at.y }, 0.4f, { 0.6f, 0.75f, 1.0f, 0.5f }, true });
            }
        }
        if (!IsFinalFloor()) {
            draw(TrapdoorModel, session_->world.RoomCenter(layout.exitRoom), { 0.10f, 0.08f, 0.06f, 1.0f });
        }
        else if (IsWayUpOpen()) {   // the way up: a column of warm light
            const auto at = GetWayUp();
            renderingSystem_.DrawLight(Systems::Rendering::PointLight{ { at.x, 2.0f, at.y }, { 1.0f, 0.88f, 0.6f, 1.0f }, 7.0f, 2.2f });
            renderingSystem_.DrawParticle(Systems::Rendering::ParticleRenderData{ { at.x, 0.1f, at.y }, WayUpRadius * 1.6f, { 1.0f, 0.85f, 0.5f, 0.8f }, true });
        }
    }

    void GameEngine::WriteFloor(Systems::Persistence::SaveData& data) const {
        std::vector<std::int32_t> cleared;
        std::vector<std::int32_t> chests;
        for (std::size_t i = 0; i < session_->rooms.size(); ++i) {
            if (session_->rooms[i].cleared) cleared.push_back(static_cast<std::int32_t>(i));
            if (session_->rooms[i].chestOpened) chests.push_back(static_cast<std::int32_t>(i));
        }
        data["floor.seed"] = std::format("{}", session_->baseSeed);
        data["floor.depth"] = std::format("{}", session_->depth);
        data["floor.cycle"] = std::format("{}", session_->cycle);
        std::string mutators;
        for (const auto& key : session_->mutators) mutators += key + ";";
        data["floor.mutators"] = mutators;
        data["floor.cleared"] = JoinIndices(cleared);
        data["floor.chests"] = JoinIndices(chests);
        // Gates opened, the key's fall, the candles' states ("lit bits" per puzzle)
        std::vector<std::int32_t> gates;
        for (std::size_t i = 0; i < session_->features.Gates().size(); ++i) {
            if (session_->features.Gates()[i].open) gates.push_back(static_cast<std::int32_t>(i));
        }
        data["floor.gates"] = JoinIndices(gates);
        data["floor.key"] = session_->features.KeyDropped() ? "1" : "0";
        data["floor.waystones"] = session_->features.WaystonesAwake() ? "1" : "0";
        std::vector<std::int32_t> candles;
        for (const auto& puzzle : session_->features.Puzzles()) {
            std::int32_t bits = 0;
            for (std::size_t c = 0; c < puzzle.candles.size(); ++c) bits |= puzzle.candles[c].lit ? (1 << c) : 0;
            candles.push_back(bits);
        }
        data["floor.candles"] = JoinIndices(candles);
        data["floor.objective"] = session_->objective.done ? "1" : "0";
    }

    // Rebuild the saved floor (same run seed and depth: same layout) and what was done on it;
    // rooms that were not cleared raise their enemies again
    void GameEngine::ReadFloor(const Systems::Persistence::SaveData& data) {
        const auto field = [&](const char* key) -> std::optional<std::string> {
            const auto it = data.find(key);
            if (it == data.end()) return std::nullopt;
            return it->second;
        };
        const auto seedText = field("floor.seed");
        const auto depthText = field("floor.depth");
        std::uint32_t seed = 0;
        std::int32_t depth = 0;
        if (!seedText || !depthText) return;
        if (std::from_chars(seedText->data(), seedText->data() + seedText->size(), seed).ec != std::errc{}) return;
        if (std::from_chars(depthText->data(), depthText->data() + depthText->size(), depth).ec != std::errc{} || depth < 1) return;

        session_->baseSeed = seed;
        std::int32_t cycle = 0;   // saves from before New Game+ have none
        if (const auto cycleText = field("floor.cycle")) std::from_chars(cycleText->data(), cycleText->data() + cycleText->size(), cycle);
        session_->cycle = std::max(0, cycle);
        // Its mutators (older saves have none kept: drawn again from the seed)
        session_->mutators.clear();
        for (const auto& key : SplitKeys(field("floor.mutators").value_or(""))) {
            if (!key.empty() && content_->FindMutator(key)) session_->mutators.push_back(key);
        }
        ChooseMutators();
        StartFloor(depth);
        for (const auto index : ParseIndices(field("floor.cleared").value_or(""))) {
            if (index < 0 || static_cast<std::size_t>(index) >= session_->rooms.size()) continue;
            session_->rooms[static_cast<std::size_t>(index)].triggered = true;
            session_->rooms[static_cast<std::size_t>(index)].cleared = true;
        }
        for (const auto index : ParseIndices(field("floor.gates").value_or(""))) {
            if (index >= 0) session_->features.Open(static_cast<std::size_t>(index), session_->world);
        }
        session_->features.SetKeyDropped(field("floor.key").value_or("0") == "1");
        session_->features.SetWaystonesAwake(field("floor.waystones").value_or("0") == "1");
        const auto candles = ParseIndices(field("floor.candles").value_or(""));
        for (std::size_t p = 0; p < candles.size() && p < session_->features.Puzzles().size(); ++p) {
            auto& puzzle = session_->features.Puzzles()[p];
            for (std::size_t c = 0; c < puzzle.candles.size(); ++c) puzzle.candles[c].lit = (candles[p] >> c) & 1;
            puzzle.solved = std::ranges::all_of(puzzle.candles, &PuzzleCandle::lit);
        }
        for (const auto index : ParseIndices(field("floor.chests").value_or(""))) {
            if (index >= 0 && static_cast<std::size_t>(index) < session_->rooms.size()) session_->rooms[static_cast<std::size_t>(index)].chestOpened = true;
        }
        session_->objective.done = field("floor.objective").value_or("0") == "1";
    }


    // What the minimap marks: the trapdoor, unopened chests, and enemies in sight
    void GameEngine::DrawMinimap() {
        if (!session_->dungeonMode || !session_->playerId || session_->characterScreen.IsOpen()) return;
        const auto& layout = session_->world.Layout();

        MinimapMarkers markers;
        markers.player = session_->playerPosition;
        markers.exit = session_->world.RoomCenter(layout.exitRoom);
        for (std::size_t i = 0; i < layout.rooms.size() && i < session_->rooms.size(); ++i) {
            if ((layout.rooms[i].type == RoomType::Treasure || layout.rooms[i].type == RoomType::Puzzle) && !session_->rooms[i].chestOpened) {
                markers.chests.push_back(session_->world.RoomCenter(static_cast<std::int32_t>(i)));
            }
        }
        for (const auto& enemy : session_->encounter.GetEnemies()) {
            if (!enemy.IsDead() && session_->world.LineOfSight(session_->playerPosition, enemy.position)) markers.enemies.push_back(enemy.position);
        }
        const auto& objective = session_->objective;
        if (!objective.done && objective.room >= 0 && objective.kind != ObjectiveKind::ClearFloor) markers.objective = objective.at;
        session_->minimap.Draw(renderingSystem_, session_->world, markers);
    }

    // ------------------------------------------------------------------------------------------
    // The merchant (rest floors)
    // ------------------------------------------------------------------------------------------

    // Potions and ammunition without end, and a few pieces of gear rolled for this depth
    void GameEngine::StockMerchant() {
        session_->stock.clear();
        const auto add = [this](ItemRef item, std::int32_t quantity, bool unlimited) {
            if (!item.IsValid()) return;
            session_->stock.push_back(StockEntry{ item, quantity, PriceOf(item) * quantity, unlimited });
        };
        add(ItemRef::FromKey(*content_, HealingPotion), 1, true);
        for (const auto& consumable : content_->GetConsumables()) {
            if (consumable.IsAmmunition()) add(ItemRef{ ItemKind::Consumable, consumable.id }, MerchantArrowBundle, true);
        }
        // Companions to hire (AllyParty::MaxAllies at once)
        for (const auto& ally : content_->GetAllies()) {
            if (!ally.summoned) session_->stock.push_back(StockEntry{ ItemRef{}, 1, ally.price, false, &ally });
        }
        if (const auto* table = content_->FindLootTable(MerchantStockTable)) {
            for (std::int32_t i = 0; i < MerchantGearCount; ++i) {
                for (const auto& drop : session_->lootRoller.Roll(*table, *content_)) {
                    if (drop.item.IsValid()) add(RollDrop(drop.item), 1, false);
                }
            }
        }
    }

    std::int32_t GameEngine::PriceOf(ItemRef item) const {
        const auto base = session_->rolls.BaseOf(item);
        std::int32_t value = 0;
        if (base.kind == ItemKind::Weapon) value = content_->FindWeapon(base.id)->value;
        else if (base.kind == ItemKind::Armor) value = content_->FindArmor(base.id)->value;
        else if (base.kind == ItemKind::Consumable) value = content_->FindConsumable(base.id)->value;
        const auto* rolled = session_->rolls.Find(item);
        // Rarer and deeper is dearer: the rarity's multiplier, and a tenth more for each item level
        const float multiplier = (rolled && rolled->rarity ? rolled->rarity->priceMultiplier : 1.0f)
                               * (rolled ? 1.0f + 0.1f * static_cast<float>(rolled->level - 1) : 1.0f);
        return std::max(1, static_cast<std::int32_t>(std::lround(static_cast<float>(value) * multiplier)));
    }

    bool GameEngine::BuyFromMerchant(std::size_t index) {
        if (!NearMerchant() || index >= session_->stock.size()) return false;
        const auto entry = session_->stock[index];
        if (session_->gold < entry.price) return false;
        if (entry.ally) {
            if (!HireAlly(entry.ally->key)) return false;   // the party is full
            session_->gold -= entry.price;
            session_->stock.erase(session_->stock.begin() + static_cast<std::ptrdiff_t>(index));
            return true;
        }
        if (GiveItemRef(entry.item, entry.quantity) < entry.quantity) return false;   // the bag is full
        session_->gold -= entry.price;
        if (!entry.unlimited) session_->stock.erase(session_->stock.begin() + static_cast<std::ptrdiff_t>(index));
        return true;
    }

    bool GameEngine::SellToMerchant(ItemRef item) {
        if (!NearMerchant() || !item.IsValid()) return false;
        const auto inBag = std::ranges::any_of(GetInventory(), [&](const Inventory::InventoryItem& stack) { return stack.itemId == item.Pack(); });
        if (!inBag || !session_->inventoryService.RemoveItem(*session_->playerId, item.Pack(), 1).success) return false;
        session_->gold += SellPriceOf(item);
        return true;
    }

    std::int32_t GameEngine::RetrainCost() const {
        const auto* player = PlayerCharacter();
        return RetrainGoldPerLevel * (player ? player->GetLevel() : 1);
    }

    std::int32_t GameEngine::ForgetPathCost() const {
        const auto* player = PlayerCharacter();
        return ForgetPathGoldPerLevel * (player ? player->GetLevel() : 1);
    }

    bool GameEngine::Retrain() {
        if (!NearMerchant() || !session_->playerId || session_->gold < RetrainCost()) return false;
        const auto cost = RetrainCost();
        if (session_->characterService.Retrain(*session_->playerId) <= 0) return false;
        session_->gold -= cost;
        return true;
    }

    bool GameEngine::ForgetPath() {
        if (!NearMerchant() || session_->path.empty() || session_->gold < ForgetPathCost()) return false;
        session_->gold -= ForgetPathCost();
        session_->path.clear();   // its bonuses go with it (they follow GetPlayerPath); the cards offer the paths again
        return true;
    }

    // The merchant's wares to buy, then the bag to sell
    std::vector<ScreenRow> GameEngine::BuildTradeRows() const {
        std::vector<ScreenRow> rows;
        const auto heading = [&](std::string text) { rows.push_back(ScreenRow{ std::move(text), {}, ScreenAction::None, true, true }); };
        heading(std::format("Buy - you have {} gold", session_->gold));
        for (std::size_t i = 0; i < session_->stock.size(); ++i) {
            const auto& entry = session_->stock[i];
            if (entry.ally) {
                const bool full = session_->allies.Companions() >= AllyParty::MaxAllies;
                ScreenRow row{ std::format("Hire: {}", entry.ally->name), full ? std::string("party full") : std::format("{} gold", entry.price) };
                row.action = ScreenAction::Buy;
                row.index = i;
                row.color = Systems::Rendering::Color{ 0.55f, 0.95f, 0.55f, 1.0f };
                row.enabled = !full && session_->gold >= entry.price;
                rows.push_back(std::move(row));
                continue;
            }
            ScreenRow row{ entry.quantity > 1 ? std::format("{} x{}", ItemName(entry.item), entry.quantity) : ItemName(entry.item), std::format("{} gold", entry.price) };
            row.action = ScreenAction::Buy;
            row.index = i;
            row.item = entry.item;
            row.color = RarityColorOf(entry.item);
            row.enabled = session_->gold >= entry.price;
            rows.push_back(std::move(row));
        }
        // The merchant's teaching: the respec (game-design.md)
        if (const auto* player = PlayerCharacter()) {
            heading("Training");
            std::int32_t assigned = 0;
            for (const auto& [attribute, count] : session_->characterService.GetAssignedPoints(*session_->playerId)) assigned += count;
            ScreenRow retrain{ std::format("Retrain ({} points back)", assigned), assigned > 0 ? std::format("{} gold", RetrainCost()) : std::string("none assigned") };
            retrain.action = ScreenAction::Retrain;
            retrain.enabled = assigned > 0 && session_->gold >= RetrainCost();
            rows.push_back(std::move(retrain));
            const auto* path = GetPlayerPath();
            ScreenRow forget{ path ? std::format("Forget the {} path", path->name) : std::string("Forget a path"), path ? std::format("{} gold", ForgetPathCost()) : std::string("no path yet") };
            forget.action = ScreenAction::ForgetPath;
            forget.enabled = path && session_->gold >= ForgetPathCost() && player->GetLevel() >= Content::ClassDefinition::SpecializationLevel;
            rows.push_back(std::move(forget));
        }
        heading("Sell");
        const auto bag = GetInventory();
        if (bag.empty()) rows.push_back(ScreenRow{ "Nothing to sell" });
        for (const auto& stack : bag) {
            const auto item = ItemRef::Unpack(stack.itemId);
            ScreenRow row{ stack.quantity > 1 ? std::format("{} x{}", stack.name, stack.quantity) : stack.name, std::format("{} gold", SellPriceOf(item)) };
            row.action = ScreenAction::Sell;
            row.item = item;
            row.color = RarityColorOf(item);
            rows.push_back(std::move(row));
        }
        return rows;
    }

    // Interact by the merchant opens the trade; up and down move, confirm buys or sells, back closes
    void GameEngine::UpdateTradeScreen() {
        const auto triggered = [this](std::string_view action) { return inputSystem_.IsActionTriggered(std::string(action)); };
        auto& trade = session_->trade;
        if (!trade.IsOpen()) {
            if (!session_->characterScreen.IsOpen() && NearMerchant() && triggered(InteractAction)) {
                trade.Open();
                trade.SetRows(BuildTradeRows());
                PlaySound(GameSound::ScreenOpen);
            }
            return;
        }
        if (triggered(InteractAction) || triggered(MenuBackAction) || triggered(CharacterScreenAction) || !NearMerchant()) {
            trade.Close();
            PlaySound(GameSound::ScreenClose);
            return;
        }
        trade.SetRows(BuildTradeRows());
        if (triggered(MenuUpAction)) trade.Step(-1);
        if (triggered(MenuDownAction)) trade.Step(+1);
        if (triggered(MenuConfirmAction)) {
            if (const auto* row = trade.Selected(); row && row->enabled) {
                bool done = false;
                switch (row->action) {
                case ScreenAction::Buy: done = BuyFromMerchant(row->index); break;
                case ScreenAction::Sell: done = SellToMerchant(row->item); break;
                case ScreenAction::Retrain: done = Retrain(); break;
                case ScreenAction::ForgetPath: done = ForgetPath(); break;
                default: break;
                }
                PlaySound(done ? GameSound::Gold : GameSound::NoMana);
            }
        }
        trade.SetRows(BuildTradeRows());
    }

    // The merchant (idling, facing the room), the shrine with its candles (lit until used), and
    // their light
    void GameEngine::DrawRestPlace(const Systems::Rendering::Color& tint) {
        if (!assets_.models.loaded) return;
        if (session_->merchant) {
            const auto model = ModelOf(MerchantModel);
            Systems::Rendering::ModelRenderData body{ model, { session_->merchant->x, 0.0f, session_->merchant->y }, 0.0f, PlayerModelScale, tint };
            if (const auto idle = renderingSystem_.FindAnimation("Idle_A")) {
                body.animation.current = { *idle, static_cast<float>(session_->gameTimeSeconds), true };
            }
            renderingSystem_.DrawModel(body);
        }
        if (session_->shrine) {
            const Systems::Rendering::Vector3 at{ session_->shrine->x, 0.0f, session_->shrine->y };
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(ShrineModel), at, 0.0f, ModelScale * 0.6f, tint });
            if (!session_->shrineUsed) {
                renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(CandlesModel), { at.x, 0.0f, at.z + 0.55f }, 0.0f, ModelScale, tint });
                renderingSystem_.DrawLight(Systems::Rendering::PointLight{ { at.x, 1.2f, at.z + 0.4f }, { 1.0f, 0.78f, 0.45f, 1.0f }, 4.5f, 1.3f });
            }
        }
    }

    // The floor's props, and its traps: a grate over the cell, the spikes rising through it
    void GameEngine::DrawDecor(const Systems::Rendering::Color& tint) {
        if (!assets_.models.loaded || !session_->dungeonMode) return;
        const auto view = GetViewArea();
        for (const auto& prop : session_->decor.Props()) {
            if (!view.Contains(prop.position, 2.0f)) continue;
            const auto model = ModelOf(prop.model);
            if (model == Systems::Rendering::InvalidModelId) continue;
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ model, { prop.position.x, 0.0f, prop.position.y }, prop.yaw, ModelScale, tint });
        }
        for (const auto& trap : session_->decor.Traps()) {
            if (!view.Contains(trap.center, WorldMap::CellTiles)) continue;
            const float raise = FloorDecor::Raise(trap, session_->gameTimeSeconds);
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(FloorDecor::GrateModel), { trap.center.x, -0.03f, trap.center.y }, 0.0f, ModelScale, tint });
            // The spikes stand a tile tall: sunk below the floor, they come up through the grate
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(FloorDecor::SpikesModel), { trap.center.x, -1.0f + 0.65f * raise, trap.center.y }, 0.0f, ModelScale, tint });
        }
    }

    // ------------------------------------------------------------------------------------------
    // Gates, secret walls, candle puzzles (design-dungeon-and-world.md 4.3, 6.3, 8.3)
    // ------------------------------------------------------------------------------------------

    // The key falls in its room once that room is clear; a locked gate opens for a key (one is
    // spent); a secret wall breaks under a blow; Interact by a candle touches it
    void GameEngine::UpdateFeatures() {
        auto& features = session_->features;
        const auto& layout = session_->world.Layout();
        features.Update(1.0f / 60.0f);
        for (const auto& gate : features.Gates()) {   // a sinking gate grinds up dust
            if ((gate.kind == GateKind::Locked || gate.kind == GateKind::Lever) && gate.open && gate.openSeconds < GateSinkSeconds) {
                session_->effects.Stream(ParticleEffect::RiseDust, { gate.center.x, 0.03f, gate.center.y }, 40.0f, 1.0f / 60.0f);
            }
        }
        const auto keyRoom = features.KeyRoom();
        if (keyRoom >= 0 && !features.KeyDropped() && session_->rooms[static_cast<std::size_t>(keyRoom)].cleared) {
            features.SetKeyDropped(true);
            GroundItem key{};
            key.id = session_->nextGroundItemId++;
            key.item = ItemRef::FromKey(*content_, KeyItem);
            key.position = session_->world.RoomCenter(keyRoom);
            if (key.item.IsValid()) {
                session_->groundItems.push_back(key);
                session_->combatText.Add("A KEY!", { key.position.x, 1.0f, key.position.y }, { 0.95f, 0.85f, 0.45f, 1.0f }, 2.5f);
            }
        }

        const auto hero = session_->playerPosition;
        for (std::size_t i = 0; i < features.Gates().size(); ++i) {
            auto& gate = features.Gates()[i];
            if (gate.open) continue;
            const float distance = Encounter::Distance(gate.center, hero);
            if (distance > GateReach * 2.0f) gate.warned = false;
            if (gate.kind == GateKind::Locked && distance <= GateReach) {
                if (CountItem(KeyItem) > 0) {
                    session_->inventoryService.RemoveItem(*session_->playerId, ItemRef::FromKey(*content_, KeyItem).Pack(), 1);
                    features.Open(i, session_->world);
                    session_->combatText.Add("UNLOCKED", { gate.center.x, 1.4f, gate.center.y }, { 0.95f, 0.85f, 0.45f, 1.0f }, 2.5f);
                    PlaySound(GameSound::GateOpens, gate.center);
                }
                else if (!gate.warned) {
                    gate.warned = true;
                    session_->combatText.Add("LOCKED - FIND THE KEY", { gate.center.x, 1.4f, gate.center.y }, { 0.85f, 0.85f, 0.85f, 1.0f }, 2.5f);
                    PlaySound(GameSound::NoMana, gate.center);
                }
            }
            if ((gate.kind == GateKind::Lever || gate.kind == GateKind::Chasm) && distance <= GateReach && !gate.warned) {
                gate.warned = true;
                session_->combatText.Add(gate.kind == GateKind::Chasm ? "A CHASM - A CRANK BRIDGES IT" : "SHUT - A LEVER OPENS IT",
                                         { gate.center.x, 1.4f, gate.center.y }, { 0.85f, 0.85f, 0.85f, 1.0f }, 2.5f);
                PlaySound(GameSound::NoMana, gate.center);
            }
            // A blow at a cracked wall (a swing, facing it, close enough) breaks it
            if (gate.kind == GateKind::Secret && session_->playerCombat.swinging && !session_->playerCombat.shooting && distance <= PlayerReach + 1.0f) {
                const auto forward = Forward(session_->playerFacingYaw);
                const float facing = ((gate.center.x - hero.x) * forward.x + (gate.center.y - hero.y) * forward.y) / std::max(distance, 0.01f);
                if (facing > 0.5f) {
                    features.Open(i, session_->world);
                    session_->effects.Emit(ParticleEffect::BoneDust, { gate.center.x, 0.6f, gate.center.y }, 60, 1.6f);
                    session_->combatText.Add("A SECRET PASSAGE!", { gate.center.x, 1.4f, gate.center.y }, { 0.95f, 0.85f, 0.45f, 1.0f }, 3.0f);
                    PlaySound(GameSound::WallBreaks, gate.center);
                }
            }
        }

        // The far waystone awakens when the hero first reaches it
        const auto& waystones = features.Waystones();
        if (waystones.size() == 2 && !features.WaystonesAwake() && Encounter::Distance(waystones[1].position, hero) <= WaystoneReach) {
            features.SetWaystonesAwake(true);
            session_->combatText.Add("A WAYSTONE AWAKENS", { waystones[1].position.x, 1.2f, waystones[1].position.y }, { 0.55f, 0.85f, 1.0f, 1.0f }, 3.0f);
            session_->effects.Emit(ParticleEffect::LevelUp, { waystones[1].position.x, 0.1f, waystones[1].position.y }, 40, 1.0f);
            PlaySound(GameSound::LevelUp, waystones[1].position);
            session_->events.Publish(FeatureActivatedEvent{ FeatureKind::Waystone, waystones[1].position });
        }

        // Levers, waystones, and candles: Interact acts on the nearest within reach
        if (!inputSystem_.IsActionTriggered(std::string(InteractAction))) return;
        if (session_->portal && session_->restFloor && Encounter::Distance(session_->portal->gate, hero) <= PortalReach) {
            ReturnThroughPortal();
            return;
        }
        for (std::size_t l = 0; l < features.Levers().size(); ++l) {
            const auto& lever = features.Levers()[l];
            if (lever.pulled || Encounter::Distance(lever.position, hero) > LeverReach) continue;
            PullLever(l);
            return;
        }
        for (std::size_t w = 0; w < waystones.size(); ++w) {
            if (Encounter::Distance(waystones[w].position, hero) > WaystoneReach) continue;
            TravelByWaystone(w);
            return;
        }
        for (std::size_t p = 0; p < features.Puzzles().size(); ++p) {
            const auto& puzzle = features.Puzzles()[p];
            for (std::size_t c = 0; c < puzzle.candles.size(); ++c) {
                if (Encounter::Distance(puzzle.candles[c].position, hero) <= CandleReach) {
                    TouchCandle(p, c);
                    return;
                }
            }
        }
        (void)layout;
    }

    void GameEngine::PullLever(std::size_t index) {
        auto& features = session_->features;
        if (index >= features.Levers().size()) return;
        const auto lever = features.Levers()[index];
        if (!features.Pull(index, session_->world)) return;
        const auto& gate = features.Gates()[lever.gate];
        session_->combatText.Add(gate.kind == GateKind::Chasm ? "A BRIDGE SWINGS ACROSS" : "A GATE GRINDS OPEN", { lever.position.x, 1.4f, lever.position.y }, { 0.95f, 0.85f, 0.45f, 1.0f }, 2.5f);
        PlaySound(GameSound::CandleTouched, lever.position);
        PlaySound(GameSound::GateOpens, gate.center);
        session_->events.Publish(FeatureActivatedEvent{ FeatureKind::Lever, lever.position });
    }

    bool GameEngine::TravelByWaystone(std::size_t from) {
        auto& features = session_->features;
        const auto& waystones = features.Waystones();
        if (from >= waystones.size() || waystones.size() != 2 || !IsPlayerAlive()) return false;
        const auto& here = waystones[from];
        if (!features.WaystonesAwake()) {
            session_->combatText.Add("ITS TWIN SLEEPS", { here.position.x, 1.2f, here.position.y }, { 0.8f, 0.8f, 0.8f, 1.0f }, 2.0f);
            PlaySound(GameSound::NoMana, here.position);
            return false;
        }
        const bool threatened = std::ranges::any_of(session_->encounter.GetEnemies(), [&](const Enemy& enemy) {
            return (enemy.state == EnemyState::Chasing || enemy.state == EnemyState::Attacking) && Encounter::Distance(enemy.position, session_->playerPosition) <= WaystoneQuietRadius;
        });
        if (threatened) {
            session_->combatText.Add("ENEMIES ARE NEAR", { here.position.x, 1.2f, here.position.y }, { 0.85f, 0.85f, 0.85f, 1.0f }, 2.0f);
            PlaySound(GameSound::NoMana, here.position);
            return false;
        }
        // Arrive beside the other stone (not on it: the next Interact is a choice)
        const auto& there = waystones[1 - from];
        WorldPoint at{ there.position.x - 1.0f, there.position.y };
        if (!session_->world.CircleFits(at, PlayerRadius)) at = session_->world.RoomCenter(there.room);
        session_->effects.Emit(ParticleEffect::LevelUp, { session_->playerPosition.x, 0.1f, session_->playerPosition.y }, 30, 1.0f);
        session_->playerPosition = at;
        session_->characterService.PlaceCharacter(*session_->playerId, ToTile(at));
        session_->camera.SnapTo({ at.x, at.y });
        session_->order = {};
        session_->allies.PlaceAround(session_->world, at, false);
        session_->effects.Emit(ParticleEffect::LevelUp, { at.x, 0.1f, at.y }, 30, 1.0f);
        PlaySound(GameSound::Descend, at);
        session_->events.Publish(FeatureActivatedEvent{ FeatureKind::Waystone, at });
        return true;
    }

    std::string GameEngine::PortalBlocker() const {
        if (!session_->dungeonMode || !session_->playerId || !IsPlayerAlive()) return "NOWHERE TO GO";
        if (session_->restFloor) return "YOU ARE AT REST";
        if (!RestDepthAbove(session_->depth)) return "NO RESTING PLACE ABOVE";
        const bool threatened = std::ranges::any_of(session_->encounter.GetEnemies(), [&](const Enemy& enemy) {
            return (enemy.state == EnemyState::Chasing || enemy.state == EnemyState::Attacking) && Encounter::Distance(enemy.position, session_->playerPosition) <= WaystoneQuietRadius;
        });
        return threatened ? "ENEMIES ARE NEAR" : std::string{};
    }

    bool GameEngine::OpenPortal() {
        if (!PortalBlocker().empty()) return false;
        Session::PortalReturn back;
        back.depth = session_->depth;
        WriteFloor(back.floor);
        back.position = session_->playerPosition;
        back.groundItems = session_->groundItems;
        const auto from = session_->playerPosition;
        session_->effects.Emit(ParticleEffect::LevelUp, { from.x, 0.1f, from.y }, 40, 1.0f);
        PlaySound(GameSound::Descend, from);

        StartFloor(*RestDepthAbove(session_->depth));
        // The portal stands in the entrance, before the hero (clear of the merchant and the shrine)
        const auto center = session_->world.RoomCenter(session_->world.Layout().entranceRoom);
        back.gate = { center.x, center.y + 1.6f };
        if (!session_->world.CircleFits(back.gate, 0.5f)) back.gate = { center.x, center.y + 0.8f };
        session_->portal = std::move(back);
        session_->combatText.Add("THE PORTAL HOLDS", { center.x, 1.6f, center.y }, { 0.75f, 0.55f, 1.0f, 1.0f }, 3.0f);
        session_->effects.Emit(ParticleEffect::LevelUp, { center.x, 0.1f, center.y }, 40, 1.0f);
        session_->events.Publish(FeatureActivatedEvent{ FeatureKind::Portal, session_->portal->gate });
        AutoSave();
        return true;
    }

    bool GameEngine::ReturnThroughPortal() {
        if (!session_->portal || !session_->restFloor || !IsPlayerAlive()) return false;
        auto back = std::move(*session_->portal);
        session_->portal.reset();
        PlaySound(GameSound::Descend, session_->playerPosition);
        ReadFloor(back.floor);   // the floor as it was left (StartFloor, then its cleared rooms, gates, ...)
        session_->groundItems = std::move(back.groundItems);
        if (session_->world.CircleFits(back.position, PlayerRadius)) {
            session_->playerPosition = back.position;
            session_->characterService.PlaceCharacter(*session_->playerId, ToTile(back.position));
            session_->camera.SnapTo({ back.position.x, back.position.y });
            session_->allies.PlaceAround(session_->world, back.position, false);
        }
        session_->effects.Emit(ParticleEffect::LevelUp, { session_->playerPosition.x, 0.1f, session_->playerPosition.y }, 40, 1.0f);
        session_->events.Publish(FeatureActivatedEvent{ FeatureKind::Portal, session_->playerPosition });
        AutoSave();
        return true;
    }

    void GameEngine::WritePortal(Systems::Persistence::SaveData& data) const {
        if (!session_->portal) return;
        const auto& back = *session_->portal;
        data["portal.depth"] = std::format("{}", back.depth);
        data["portal.x"] = std::format("{}", back.position.x);
        data["portal.y"] = std::format("{}", back.position.y);
        data["portal.gate.x"] = std::format("{}", back.gate.x);
        data["portal.gate.y"] = std::format("{}", back.gate.y);
        for (const auto& [key, value] : back.floor) data["portal." + key] = value;   // "portal.floor.seed", ...
    }

    void GameEngine::ReadPortal(const Systems::Persistence::SaveData& data) {
        session_->portal.reset();
        if (!session_->restFloor) return;
        const auto number = [&](const char* key, auto& out) {
            const auto it = data.find(key);
            return it != data.end() && std::from_chars(it->second.data(), it->second.data() + it->second.size(), out).ec == std::errc{};
        };
        Session::PortalReturn back;
        if (!number("portal.depth", back.depth) || !number("portal.x", back.position.x) || !number("portal.y", back.position.y)
            || !number("portal.gate.x", back.gate.x) || !number("portal.gate.y", back.gate.y)) return;
        for (const auto& [key, value] : data) {
            if (key.starts_with("portal.floor.")) back.floor[key.substr(7)] = value;
        }
        if (!back.floor.contains("floor.seed")) return;
        session_->portal = std::move(back);
    }

    void GameEngine::TouchCandle(std::size_t puzzleIndex, std::size_t candle) {
        auto& puzzles = session_->features.Puzzles();
        if (puzzleIndex >= puzzles.size() || candle >= puzzles[puzzleIndex].candles.size()) return;
        auto& puzzle = puzzles[puzzleIndex];
        if (puzzle.solved) return;
        puzzle.Touch(candle);
        const auto at = puzzle.candles[candle].position;
        PlaySound(GameSound::CandleTouched, at);
        if (!puzzle.solved) return;
        const auto chest = session_->world.RoomCenter(puzzle.room);
        session_->combatText.Add("THE CANDLES BURN AS ONE", { chest.x, 1.2f, chest.y }, { 0.95f, 0.85f, 0.45f, 1.0f }, 3.0f);
        EmitChestEffect(chest);
        PlaySound(GameSound::LevelUp, chest);
    }

    // Closed gates across their corridors (an opened one sinks into the floor); the candles, the
    // lit ones with their flames and light
    void GameEngine::DrawFeatures(const Systems::Rendering::Color& tint) {
        if (!assets_.models.loaded) return;
        const auto view = GetViewArea();
        for (const auto& gate : session_->features.Gates()) {
            if (!view.Contains(gate.center, WorldMap::CellTiles)) continue;
            const auto model = ModelOf(gate.kind == GateKind::Secret ? SecretWallModel : GateModel);
            if (gate.kind == GateKind::Secret) {
                // Broken: it shudders and falls in on itself, faster and faster, in a cloud of dust
                const float t = gate.open ? gate.openSeconds / WallCrumbleSeconds : 0.0f;
                if (t >= 1.0f) continue;
                const float shudder = gate.open ? 0.06f * (1.0f - t) * std::sin(gate.openSeconds * 70.0f) : 0.0f;
                renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ model,
                    { gate.center.x + shudder, -2.2f * t * t, gate.center.y + shudder }, gate.yaw, ModelScale, tint });
                continue;
            }
            if (gate.kind == GateKind::Chasm) {
                // Nothing over the drop; turned, the crank swings planks up across it, settling into place
                if (!gate.open) continue;
                const float t = std::min(1.0f, gate.openSeconds / BridgeSwingSeconds);
                const float rise = 1.0f - (1.0f - t) * (1.0f - t);
                const auto plank = ModelOf(BridgeModel);
                const auto corner = session_->world.CellCorner(gate.cellX, gate.cellY);
                for (std::int32_t dy = 0; dy < static_cast<std::int32_t>(WorldMap::CellTiles); ++dy) {
                    for (std::int32_t dx = 0; dx < static_cast<std::int32_t>(WorldMap::CellTiles); ++dx) {
                        renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ plank,
                            { corner.x + static_cast<float>(dx) + 0.5f, -1.5f * (1.0f - rise) - 0.05f, corner.y + static_cast<float>(dy) + 0.5f }, gate.yaw, ModelScale, tint });
                    }
                }
                continue;
            }
            // A gate sinks into the floor, slowing as it goes, grinding up dust
            const float t = gate.open ? std::min(1.0f, gate.openSeconds / GateSinkSeconds) : 0.0f;
            if (t >= 1.0f) continue;
            const float sink = 1.0f - (1.0f - t) * (1.0f - t);
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ model, { gate.center.x, -2.0f * sink, gate.center.y }, gate.yaw, ModelScale, tint });
        }
        // Ice walls: icy wall segments across the way, fading as they melt
        for (const auto& wall : session_->iceWalls) {
            const float fade = std::clamp(wall.secondsLeft, 0.0f, 1.0f);
            for (const auto& [x, y] : wall.cells) {
                const auto center = session_->world.CellCenter(x, y);
                if (!view.Contains(center, WorldMap::CellTiles)) continue;
                renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ assets_.models.wall, { center.x, -1.0f * (1.0f - fade), center.y }, wall.yaw, ModelScale,
                                                                                { 0.55f, 0.8f, 1.0f, 1.0f } });
            }
        }
        // Arcane Sight: a glow on the cracked walls and the traps within reach
        if (session_->revealSeconds > 0.0f) {
            const float glow = std::clamp(session_->revealSeconds, 0.0f, 1.0f);
            for (const auto& gate : session_->features.Gates()) {
                if (gate.kind != GateKind::Secret || gate.open || !view.Contains(gate.center, WorldMap::CellTiles)) continue;
                Systems::Rendering::PointLight light{};
                light.position = { gate.center.x, 1.0f, gate.center.y };
                light.color = { 0.55f, 0.75f, 1.0f, 1.0f };
                light.radius = 3.0f;
                light.intensity = glow;
                renderingSystem_.DrawLight(light);
            }
            for (const auto& trap : session_->decor.Traps()) {
                if (!view.Contains(trap.center, WorldMap::CellTiles)) continue;
                renderingSystem_.DrawParticle(Systems::Rendering::ParticleRenderData{ { trap.center.x, 0.2f, trap.center.y }, 0.35f, { 1.0f, 0.35f, 0.3f, glow }, true });
            }
        }
        // Levers (and cranks by a chasm): the handle back until pulled, lit red, then thrown and green
        for (const auto& lever : session_->features.Levers()) {
            if (!view.Contains(lever.position, 1.0f)) continue;
            const auto model = session_->features.IsCrank(lever) ? CrankModel : lever.pulled ? LeverPulledModel : LeverModel;
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(model), { lever.position.x, 0.0f, lever.position.y }, 0.0f, ModelScale, tint });
            Systems::Rendering::PointLight light{};
            light.position = { lever.position.x, 1.0f, lever.position.y };
            light.color = lever.pulled ? Systems::Rendering::Color{ 0.4f, 1.0f, 0.5f, 1.0f } : Systems::Rendering::Color{ 1.0f, 0.3f, 0.25f, 1.0f };
            light.radius = 2.0f;
            light.intensity = 0.7f;
            renderingSystem_.DrawLight(light);
            renderingSystem_.DrawParticle(Systems::Rendering::ParticleRenderData{ light.position, 0.12f, { light.color.r, light.color.g, light.color.b, 2.0f }, true });
        }
        // The portal back (on a resting place): a grate glowing violet, motes rising from it
        if (session_->portal && session_->restFloor && view.Contains(session_->portal->gate, 1.5f)) {
            const auto gate = session_->portal->gate;
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(WaystoneModel), { gate.x, 0.01f, gate.y }, 0.0f, ModelScale * 0.6f, tint });
            Systems::Rendering::PointLight light{};
            light.position = { gate.x, 0.5f, gate.y };
            light.color = { 0.7f, 0.45f, 1.0f, 1.0f };
            light.radius = 3.5f;
            light.intensity = 1.1f;
            renderingSystem_.DrawLight(light);
            const auto t = static_cast<float>(session_->gameTimeSeconds);
            for (int i = 0; i < 6; ++i) {
                const float phase = std::fmod(t * 0.6f + static_cast<float>(i) / 6.0f, 1.0f);
                const float angle = static_cast<float>(i) * 1.047f + t;
                renderingSystem_.DrawParticle(Systems::Rendering::ParticleRenderData{ { gate.x + 0.35f * std::cos(angle), 0.1f + 1.6f * phase, gate.y + 0.35f * std::sin(angle) },
                                                                                      0.07f, { 0.75f, 0.5f, 1.0f, 2.0f * (1.0f - phase) }, true });
            }
        }
        // Waystones: a grate on the floor, dim asleep, glowing awake
        const bool awake = session_->features.WaystonesAwake();
        for (const auto& stone : session_->features.Waystones()) {
            if (!view.Contains(stone.position, 1.5f)) continue;
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(WaystoneModel), { stone.position.x, 0.01f, stone.position.y }, 0.0f, ModelScale * 0.6f, tint });
            Systems::Rendering::PointLight light{};
            light.position = { stone.position.x, 0.4f, stone.position.y };
            light.color = { 0.45f, 0.75f, 1.0f, 1.0f };
            light.radius = awake ? 3.5f : 1.5f;
            light.intensity = awake ? 1.0f : 0.3f;
            renderingSystem_.DrawLight(light);
        }
        for (const auto& puzzle : session_->features.Puzzles()) {
            for (const auto& candle : puzzle.candles) {
                if (!view.Contains(candle.position, 1.0f)) continue;
                renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(candle.lit ? LitCandleModel : CandleModel),
                    { candle.position.x, 0.0f, candle.position.y }, 0.0f, ModelScale * 1.4f, tint });
                if (!candle.lit) continue;
                const Systems::Rendering::Vector3 flame{ candle.position.x, 0.78f, candle.position.y };
                renderingSystem_.DrawParticle(Systems::Rendering::ParticleRenderData{ flame, 0.18f, { 1.0f, 0.65f, 0.25f, 2.2f }, true });
                Systems::Rendering::PointLight light{};
                light.position = flame;
                light.color = { 1.0f, 0.6f, 0.25f, 1.0f };
                light.radius = 3.0f;
                light.intensity = 0.8f;
                renderingSystem_.DrawLight(light);
            }
        }
    }

    // ------------------------------------------------------------------------------------------
    // Objectives and bounties (design-dungeon-and-world.md 8.2; objectives.json)
    // ------------------------------------------------------------------------------------------

    // The floor's objective, from its own seed; a relic or a captive somewhere free in its room
    void GameEngine::SetUpObjective(std::int32_t depth) {
        auto& objective = session_->objective;
        objective = ChooseObjective(session_->world, FloorSeed(session_->baseSeed, depth), content_->GetObjectives(), session_->restFloor || depth == FinalDepth);
        if (objective.kind != ObjectiveKind::Retrieve && objective.kind != ObjectiveKind::Rescue) return;
        const auto center = session_->world.RoomCenter(objective.room);
        for (const auto [dx, dy] : { std::pair{ 1.3f, 1.3f }, std::pair{ -1.3f, 1.3f }, std::pair{ 1.3f, -1.3f }, std::pair{ -1.3f, -1.3f }, std::pair{ 0.0f, 0.0f } }) {
            const WorldPoint at{ center.x + dx, center.y + dy };
            if (session_->world.CircleFits(at, 0.6f)) {
                objective.at = at;
                break;
            }
        }
    }

    // A relic picked up on reaching it; a captive freed once their room is clear; the rooms counted
    void GameEngine::UpdateObjective() {
        auto& objective = session_->objective;
        if (objective.done || !IsPlayerAlive()) return;
        const float distance = Distance(objective.at, session_->playerPosition);
        switch (objective.kind) {
        case ObjectiveKind::Retrieve:
            if (distance <= RelicReach) CompleteObjective();
            break;
        case ObjectiveKind::Rescue:
            if (distance <= CaptiveReach && session_->rooms[static_cast<std::size_t>(objective.room)].cleared) {
                session_->combatText.Add("THANK YOU!", { objective.at.x, 2.0f, objective.at.y }, { 0.55f, 0.95f, 0.55f, 1.0f }, 3.0f);
                session_->effects.Emit(ParticleEffect::Healing, { objective.at.x, 0.1f, objective.at.y }, 40);
                CompleteObjective();
            }
            break;
        case ObjectiveKind::ClearFloor: {
            const auto& layout = session_->world.Layout();
            std::int32_t cleared = 0;
            for (std::size_t i = 0; i < layout.rooms.size(); ++i) {
                if (HasFight(layout.rooms[i].type) && session_->rooms[i].cleared) ++cleared;
            }
            objective.cleared = cleared;
            if (cleared >= objective.rooms) CompleteObjective();
            break;
        }
        default:
            break;
        }
    }

    // Done: gold and experience by the depth, a find at the hero's feet, and a banner
    void GameEngine::CompleteObjective() {
        auto& objective = session_->objective;
        if (objective.done || objective.kind == ObjectiveKind::None) return;
        objective.done = true;
        const auto& settings = content_->GetObjectives();
        const auto gold = settings.rewardGoldPerDepth * ChallengeDepth();
        const auto experience = settings.rewardExperiencePerDepth * ChallengeDepth();
        session_->gold += gold;
        GrantExperience(experience);
        DropLoot(ChestLootTable, session_->playerPosition);
        session_->fanfare.Show(FanfareCard{ "OBJECTIVE COMPLETE", objective.Title(), { std::format("+{} gold   +{} experience", gold, experience) },
                                            { 0.95f, 0.85f, 0.45f } });
        PlaySound(GameSound::LevelUp, session_->playerPosition);
    }

    // At a resting place: a bounty on one of the next tier's kinds
    void GameEngine::PostBounty(std::int32_t depth) {
        const auto& roster = RosterForDepth(depth + 1);
        const std::array<std::string_view, 3> kinds{ roster.light, roster.heavy, roster.caster };
        const auto* kind = content_->FindEnemy(kinds[FloorSeed(session_->baseSeed, depth) % kinds.size()]);
        if (!kind) return;
        const auto& settings = content_->GetObjectives();
        session_->bounty = Bounty{ kind->key, Plural(kind->name), settings.bountyKills, 0, settings.bountyGoldPerDepth * (ChallengeDepth() + 1) };
        session_->fanfare.Show(FanfareCard{ "A BOUNTY", std::format("Slay {} {} below", settings.bountyKills, session_->bounty.plural),
                                            { std::format("The merchant pays {} gold", session_->bounty.gold) }, { 0.85f, 0.75f, 0.55f } });
    }

    void GameEngine::CountBounty(const std::string& enemyKey) {
        auto& bounty = session_->bounty;
        if (!bounty.Active() || enemyKey != bounty.enemyKey) return;
        if (++bounty.killed < bounty.needed) return;
        session_->gold += bounty.gold;
        session_->fanfare.Show(FanfareCard{ "BOUNTY FULFILLED", std::format("{} {} slain", bounty.needed, bounty.plural),
                                            { std::format("+{} gold", bounty.gold) }, { 0.95f, 0.85f, 0.45f } });
        PlaySound(GameSound::LevelUp, session_->playerPosition);
        bounty = {};
    }

    bool GameEngine::DefeatEnemy(std::uint32_t id) {
        const auto* enemy = session_->encounter.FindEnemy(id);
        if (!enemy || !enemy->IsTargetable()) return false;
        const auto hit = session_->encounter.DamageEnemy(id, enemy->hitPoints * 10 + 1000, LB::Combat::DamageType::Arcane);
        if (!hit || !hit->killed) return false;
        session_->combatEvents.push_back(*hit);
        OnEnemyKilled(*session_->encounter.FindEnemy(id));
        return true;
    }

    // The relic (turning, glinting) or the captive in their cage
    void GameEngine::DrawObjective(const Systems::Rendering::Color& tint) {
        const auto& objective = session_->objective;
        if (!assets_.models.loaded || objective.room < 0 || !GetViewArea().Contains(objective.at, 2.0f)) return;
        const auto& settings = content_->GetObjectives();
        const Systems::Rendering::Vector3 at{ objective.at.x, 0.0f, objective.at.y };
        if (objective.kind == ObjectiveKind::Retrieve && !objective.done) {
            renderingSystem_.DrawModel(Systems::Rendering::ModelRenderData{ ModelOf(objective.model), { at.x, 0.25f, at.z },
                static_cast<float>(session_->gameTimeSeconds) * 0.8f, ModelScale * 1.3f, tint });
            renderingSystem_.DrawParticle(Systems::Rendering::ParticleRenderData{ { at.x, 0.5f, at.z }, 0.5f, { 1.0f, 0.85f, 0.4f, 0.6f }, true });
            renderingSystem_.DrawLight(Systems::Rendering::PointLight{ { at.x, 1.0f, at.z }, { 1.0f, 0.85f, 0.45f, 1.0f }, 2.5f, 0.7f });
        }
        if (objective.kind == ObjectiveKind::Rescue) {
            if (!objective.done) {
                Systems::Rendering::ModelRenderData captive{ ModelOf(settings.captiveModel), at, 0.0f, PlayerModelScale, { tint.r * 0.8f, tint.g * 0.8f, tint.b * 0.9f, tint.a } };
                if (const auto idle = renderingSystem_.FindAnimation("Idle_B")) captive.animation.current = { *idle, static_cast<float>(session_->gameTimeSeconds), true };
                renderingSystem_.DrawModel(captive);
            }
            // The cage: a side of bars on each of the four sides, stretched to stand over the captive
            constexpr float half = 0.75f;
            Systems::Rendering::Matrix4 tall;
            tall.m[5] = CageHeightStretch;
            for (const auto [dx, dz, yaw] : { std::tuple{ 0.0f, half, 0.0f }, std::tuple{ 0.0f, -half, 0.0f },
                                              std::tuple{ half, 0.0f, 1.5708f }, std::tuple{ -half, 0.0f, 1.5708f } }) {
                Systems::Rendering::ModelRenderData side{ ModelOf(settings.cageModel), { at.x + dx, 0.0f, at.z + dz }, yaw, ModelScale * 0.75f, tint };
                side.transform = tall;
                renderingSystem_.DrawModel(side);
            }
        }
    }

    // ------------------------------------------------------------------------------------------
    // Books of lore and the codex (design-dungeon-and-world.md 8.3; lore.json)
    // ------------------------------------------------------------------------------------------

    // One book a floor, in a room away from the entrance and the objective, its entry one of its
    // tier's (by the floor's seed: the same floor, the same book)
    void GameEngine::PlaceLoreBook(std::int32_t depth) {
        session_->book.reset();
        if (session_->restFloor || !session_->dungeonMode || depth == FinalDepth) return;   // the final floor: no book
        const auto tier = static_cast<std::int32_t>(ThemeIndexForDepth(depth)) + 1;
        std::vector<const Content::LoreDefinition*> entries;
        for (const auto& lore : content_->GetLore()) {
            if (lore.tier == tier) entries.push_back(&lore);
        }
        if (entries.empty()) return;
        std::mt19937 rng(FloorSeed(session_->baseSeed, depth) ^ 0x10EBu);
        const auto& layout = session_->world.Layout();
        std::vector<std::int32_t> rooms;
        for (std::size_t i = 0; i < layout.rooms.size(); ++i) {
            const auto index = static_cast<std::int32_t>(i);
            const auto type = layout.rooms[i].type;
            if (index == layout.entranceRoom || index == session_->objective.room || type == RoomType::Puzzle) continue;
            if (std::ranges::any_of(session_->features.Gates(), [&](const Gate& gate) { return gate.room == index; })) continue;
            rooms.push_back(index);
        }
        if (rooms.empty()) return;
        const auto room = rooms[rng() % rooms.size()];
        const auto* entry = entries[rng() % entries.size()];
        const auto center = session_->world.RoomCenter(room);
        for (const auto [dx, dy] : { std::pair{ -1.4f, 1.4f }, std::pair{ 1.4f, -1.4f }, std::pair{ -1.4f, -1.4f }, std::pair{ 1.4f, 1.4f } }) {
            const WorldPoint at{ center.x + dx, center.y + dy };
            if (session_->world.CircleFits(at, 0.5f)) {
                session_->book = LoreBook{ at, entry->key, legacy_.lore.contains(entry->key) };
                return;
            }
        }
    }

    bool GameEngine::ReadLoreBook() {
        if (!session_->book) return false;
        const auto* entry = content_->FindLore(session_->book->key);
        if (!entry) return false;
        const bool first = !legacy_.lore.contains(entry->key);
        session_->book->read = true;
        if (first) {
            auto next = legacy_;
            next.lore.insert(entry->key);
            legacy_ = next;
            SaveLegacy();
        }
        session_->fanfare.Show(FanfareCard{ entry->title, first ? "A new page for the codex" : "From the codex", WrapText(entry->text, 52),
                                            { 0.70f, 0.80f, 1.0f } });
        PlaySound(GameSound::ScreenOpen, session_->book->at);
        return true;
    }

    // The codex: how much is found, then each tier's pages (the unread as "???")
    std::vector<std::string> GameEngine::CodexLines() const {
        const auto& lore = content_->GetLore();
        const auto found = std::ranges::count_if(lore, [&](const Content::LoreDefinition& entry) { return legacy_.lore.contains(entry.key); });
        std::vector<std::string> lines{ std::format("Pages found: {} of {}", found, lore.size()), "" };
        std::int32_t tier = 0;
        for (const auto& entry : lore) {
            if (entry.tier != tier) {
                tier = entry.tier;
                const auto heading = static_cast<std::size_t>(tier) > FloorThemes.size() ? FinalFloorTitle : std::string_view(FloorThemes[static_cast<std::size_t>(tier - 1)].name);
                lines.push_back(std::format("- {} -", heading));
            }
            if (!legacy_.lore.contains(entry.key)) {
                lines.push_back("???");
                continue;
            }
            lines.push_back(entry.title);
            for (auto& line : WrapText(entry.text, 56)) lines.push_back("  " + line);
        }
        return lines;
    }

} // namespace LB::Engine
