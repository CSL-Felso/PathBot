#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <unordered_set>

using namespace geode::prelude;
using T = GameObjectType;

// Planejador: busca em profundidade com retrocesso, num jogador invisivel.
// Calcula o caminho antes de jogar e recalcula se o jogador real desviar.
// Limites: objetos moveis/triggers, dual, dash, spider orb/pad e andar em slopes.
namespace bot {
    constexpr float DT = 0.25f; // 240 passos por segundo

    struct State {
        CCPoint pos;
        double vy = 0;
        float speed = .9f, size = 1.f, rot = 0;
        int mode = 0; // cubo, nave, bola, ufo, wave, robo, spider, swing
        bool flip = false, ground = true, held = false, buffer = false;
        std::array<GameObject*, 4> used{}; // orbs/pads/portais ja ativados
    };
    struct Node { State s; int tick; int tried; };
    struct Step { bool input; CCPoint pos; };

    PlayerObject* fake = nullptr;
    std::vector<GameObject*> objects;
    std::vector<Node> stack;
    std::vector<Step> path, line; // melhor caminho e ramo atual
    int dirty = 0;
    std::unordered_set<uint64_t> seen;
    int tick = 0, base = 0, goalTick = 0, bestTick = 0, cooldown = 0;
    float goalX = 0;
    bool planning = false, ready = false, held = false, injecting = false, used = false;

    bool on() { return Mod::get()->getSavedValue<bool>("enabled", false); }
    bool active() {
        auto pl = PlayLayer::get();
        return fake && pl && on() && !pl->m_isPracticeMode && !pl->m_isPlatformer;
    }

    State read(PlayerObject* p) {
        State s;
        s.pos = p->getPosition();
        s.vy = p->m_yVelocity;
        s.speed = p->m_playerSpeed;
        s.size = p->m_vehicleSize;
        s.rot = p->getRotation();
        bool m[] = {p->m_isShip, p->m_isBall, p->m_isBird, p->m_isDart,
                    p->m_isRobot, p->m_isSpider, p->m_isSwing};
        for (int i = 0; i < 7; i++) if (m[i]) s.mode = i + 1;
        s.flip = p->m_isUpsideDown;
        s.ground = p->m_isOnGround;
        s.held = s.buffer = held;
        return s;
    }

    void load(State const& s) {
        auto f = fake;
        f->setPosition(s.pos);
        f->m_position = s.pos;
        f->m_yVelocity = s.vy;
        f->updateTimeMod(s.speed, false);
        f->m_vehicleSize = s.size;
        f->setScale(s.size);
        f->setRotation(s.rot);
        f->m_isShip = s.mode == 1;
        f->m_isBall = s.mode == 2;
        f->m_isBird = s.mode == 3;
        f->m_isDart = s.mode == 4;
        f->m_isRobot = s.mode == 5;
        f->m_isSpider = s.mode == 6;
        f->m_isSwing = s.mode == 7;
        f->m_isUpsideDown = s.flip;
        f->m_isOnGround = s.ground;
        f->m_isDead = false;
    }

    // Slope: triangulo cujo canto solido depende de flip e rotacao
    bool hitsSlope(GameObject* o, CCRect const& a, CCRect const& b) {
        float x = o->isFlipX() ? -1.f : 1.f, y = o->isFlipY() ? 1.f : -1.f;
        float rad = o->getRotation() * 3.14159265f / 180.f;
        float sx = x * std::cos(rad) + y * std::sin(rad);
        float sy = y * std::cos(rad) - x * std::sin(rad);
        float px = sx > 0 ? std::min(a.getMaxX(), b.getMaxX()) : std::max(a.getMinX(), b.getMinX());
        float py = sy > 0 ? std::min(a.getMaxY(), b.getMaxY()) : std::max(a.getMinY(), b.getMinY());
        float u = (px - b.getMidX()) / (b.size.width / 2);
        float v = (py - b.getMidY()) / (b.size.height / 2);
        return (sx > 0 ? u : -u) + (sy > 0 ? v : -v) > 0.02f;
    }

    // Orbs, pads e portais. Forcas aproximadas: ajuste se o bot errar
    void trigger(State& s, GameObject* o) {
        if (std::find(s.used.begin(), s.used.end(), o) != s.used.end()) return;
        auto t = o->m_objectType;
        bool orb = t == T::YellowJumpRing || t == T::PinkJumpRing || t == T::RedJumpRing ||
                   t == T::GravityRing || t == T::GreenRing || t == T::DropRing;
        if (orb && !s.buffer) return; // orb precisa de clique
        float dir = s.flip ? -1.f : 1.f, k = s.size < 1.f ? .8f : 1.f;
        auto jump = [&](float v) { s.vy = dir * v * k; s.ground = false; };
        auto gravity = [&](bool up) {
            if (s.flip != up) { s.flip = up; s.vy /= 2; s.ground = false; }
        };
        int id = o->m_objectID;
        if (id == 200) s.speed = .7f;
        else if (id == 201) s.speed = .9f;
        else if (id == 202) s.speed = 1.1f;
        else if (id == 203) s.speed = 1.3f;
        else if (id == 1334) s.speed = 1.6f;
        else switch (t) {
            case T::YellowJumpRing: jump(11.18f); break;
            case T::PinkJumpRing: jump(8.05f); break;
            case T::RedJumpRing: jump(15.4f); break;
            case T::DropRing: jump(-15.f); break;
            case T::GravityRing: s.flip = !s.flip; s.vy = dir * -4.47f * k; break;
            case T::GreenRing: s.flip = !s.flip; s.vy = -dir * 11.18f * k; break;
            case T::YellowJumpPad: jump(16.f); break;
            case T::PinkJumpPad: jump(10.4f); break;
            case T::RedJumpPad: jump(20.f); break;
            case T::GravityPad: jump(-6.4f); s.flip = !s.flip; break;
            case T::NormalGravityPortal: gravity(false); break;
            case T::InverseGravityPortal: gravity(true); break;
            case T::GravityTogglePortal: gravity(!s.flip); break;
            case T::CubePortal: s.mode = 0; break;
            case T::ShipPortal: s.mode = 1; s.vy /= 2; break;
            case T::BallPortal: s.mode = 2; break;
            case T::UfoPortal: s.mode = 3; s.vy /= 2; break;
            case T::WavePortal: s.mode = 4; break;
            case T::RobotPortal: s.mode = 5; break;
            case T::SpiderPortal: s.mode = 6; break;
            case T::SwingPortal: s.mode = 7; break;
            case T::MiniSizePortal: s.size = .6f; break;
            case T::RegularSizePortal: s.size = 1.f; break;
            default: return;
        }
        if (orb) s.buffer = false;
        std::rotate(s.used.begin(), s.used.begin() + 1, s.used.end());
        s.used.back() = o;
    }

    // Um passo de fisica. false = morreu
    bool step(State& s, bool input, std::vector<GameObject*> const& nearby) {
        load(s);
        if (input != s.held) {
            if (input) fake->pushButton(PlayerButton::Jump);
            else fake->releaseButton(PlayerButton::Jump);
            s.held = s.buffer = input;
        }
        fake->m_holdingButtons[1] = input;
        fake->update(DT);
        fake->m_isOnGround = false;
        float half = 15.f * s.size;
        if (fake->getPositionY() - half <= 90.f) {
            fake->setPosition({fake->getPositionX(), 90.f + half});
            fake->m_yVelocity = 0;
            fake->m_isOnGround = true;
        }
        if (fake->getPositionY() > 2500.f) return false;

        std::vector<GameObject*> triggers;
        auto mine = fake->getObjectRect();
        for (auto o : nearby) {
            auto rect = o->getObjectRect();
            auto t = o->m_objectType;
            bool hazard = t == T::Hazard || t == T::AnimatedHazard;
            if (hazard && o->m_objectRadius > 0) {
                auto c = o->getPosition();
                CCPoint p(std::clamp(c.x, mine.getMinX(), mine.getMaxX()),
                          std::clamp(c.y, mine.getMinY(), mine.getMaxY()));
                float r = o->m_objectRadius * std::max(std::abs(o->getScaleX()), std::abs(o->getScaleY()));
                if (ccpDistance(c, p) <= r + .5f) return false;
                continue;
            }
            if (!mine.intersectsRect(rect)) continue;
            if (hazard) return false;
            if (t == T::Slope) {
                if (hitsSlope(o, mine, rect)) return false;
            } else if (t == T::Solid || t == T::Breakable) {
                fake->collidedWithObject(DT, o, rect, false);
                if (fake->m_isDead) return false;
                auto p = fake->getPosition();
                CCRect inner(p.x - 4.5f * s.size, p.y - 4.5f * s.size, 9.f * s.size, 9.f * s.size);
                if (s.mode == 4 || inner.intersectsRect(rect)) return false;
                mine = fake->getObjectRect();
            } else triggers.push_back(o);
        }
        s.pos = fake->getPosition();
        s.vy = fake->m_yVelocity;
        s.rot = fake->getRotation();
        s.ground = fake->m_isOnGround;
        s.flip = fake->m_isUpsideDown;
        for (auto o : triggers) trigger(s, o);
        return true;
    }

    std::vector<GameObject*> around(float x) {
        auto it = std::lower_bound(objects.begin(), objects.end(), x - 150.f,
            [](GameObject* o, float v) { return o->getPositionX() < v; });
        std::vector<GameObject*> out;
        for (; it != objects.end() && (*it)->getPositionX() < x + 150.f; ++it)
            if (!(*it)->m_isGroupDisabled) out.push_back(*it);
        return out;
    }

    void begin(State const& s, int from, int until) {
        base = bestTick = from;
        goalTick = until;
        path.resize(from);
        line = path;
        dirty = from;
        stack = {{s, from, 0}};
        seen.clear();
        planning = true;
    }

    // Busca por ate `ms` milissegundos. Guarda sempre o melhor caminho achado
    void search(int ms) {
        using clock = std::chrono::steady_clock;
        auto end = clock::now() + std::chrono::milliseconds(ms);
        std::vector<Step> trial;
        while (planning && clock::now() < end) {
            if (stack.empty() || seen.size() > 3000000) { planning = false; break; }
            auto& node = stack.back();
            if (node.tried == 2) { stack.pop_back(); continue; }
            bool input = node.tried++ == 0 ? node.s.held : !node.s.held;
            State s = node.s;
            int t = node.tick, len = s.mode == 4 ? 2 : 4;
            auto nearby = around(s.pos.x);
            trial.clear();
            bool alive = true;
            for (int i = 0; i < len && alive; i++) {
                alive = step(s, input, nearby);
                if (alive) trial.push_back({input, s.pos});
            }
            if (!alive) continue;
            // Estados quase iguais no mesmo instante so sao testados uma vez
            uint64_t key = t;
            for (int64_t v : {(int64_t)std::lround(s.pos.y * 2), (int64_t)std::llround(s.vy * 4),
                    (int64_t)(s.mode | s.flip << 3 | s.held << 4 | s.buffer << 5 | s.ground << 6),
                    (int64_t)std::lround(s.speed * 10 + s.size * 1000)})
                key = key * 1000003u ^ (uint64_t)v;
            if (!seen.insert(key).second) continue;

            int next = t + len;
            bool done = s.pos.x >= goalX || next >= goalTick;
            line.resize(t);
            dirty = std::min(dirty, t);
            line.insert(line.end(), trial.begin(), trial.end());
            if (next > bestTick || done) {
                bestTick = next;
                path.resize(dirty);
                path.insert(path.end(), line.begin() + dirty, line.end());
                dirty = next;
            }
            if (done) { planning = false; break; }
            stack.push_back({s, next, 0});
        }
    }

    void press(GJBaseGameLayer* layer, bool down) {
        injecting = true;
        layer->handleButton(down, 1, true);
        injecting = false;
        held = down;
    }

    void draw(PlayLayer* pl) {
        auto old = pl->m_objectLayer->getChildByID("bot-path"_spr);
        if (old) old->removeFromParent();
        auto line = CCDrawNode::create();
        line->setID("bot-path"_spr);
        for (size_t i = 4; i < path.size(); i += 4)
            line->drawSegment(path[i - 4].pos, path[i].pos, .8f, {0.f, 1.f, .4f, .8f});
        pl->m_objectLayer->addChild(line, 10000);
    }
}

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool p1) {
        if (bot::active() && !bot::injecting && button == 1) return;
        GJBaseGameLayer::handleButton(down, button, p1);
    }

    // Enquanto planeja, o level fica parado
    void update(float dt) {
        auto pl = PlayLayer::get();
        if (!bot::active() || static_cast<GJBaseGameLayer*>(pl) != this)
            return GJBaseGameLayer::update(dt);
        if (!bot::ready) {
            if (!bot::planning) bot::begin(bot::read(pl->m_player1), 0, 1000000);
            bot::search(12);
            if (!bot::planning) {
                bot::ready = true;
                bot::draw(pl);
                int pct = bot::path.empty() ? 0 : bot::path.back().pos.x * 100 / bot::goalX;
                Notification::create(fmt::format("Caminho calculado: {}%", std::min(pct, 100)))->show();
                pl->resetLevel(); // reinicia level e musica juntos
            }
            return;
        }
        GJBaseGameLayer::update(dt);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto pl = PlayLayer::get();
        if (!isHalfTick && bot::ready && bot::active() &&
            static_cast<GJBaseGameLayer*>(pl) == this && !pl->m_player1->m_isDead) {
            bot::used = true;
            auto p = pl->m_player1;
            int i = bot::tick;
            // Desviou do plano ou o caminho acabou: recalcula 1,5 s a frente
            bool off = i >= (int)bot::path.size() ||
                (i > 0 && ccpDistance(p->getPosition(), bot::path[i - 1].pos) > 4.f);
            if (off && bot::cooldown-- <= 0) {
                bot::path.resize(i, {bot::held, p->getPosition()});
                bot::begin(bot::read(p), i, i + 360);
                bot::search(8);
                bot::planning = false;
                bot::cooldown = 12;
            }
            if (i < (int)bot::path.size() && bot::path[i].input != bot::held)
                bot::press(this, bot::path[i].input);
            bot::tick++;
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(PlayLayer) {
    bool init(GJGameLevel* level, bool a, bool b) {
        bot::fake = nullptr;
        bot::objects.clear();
        bot::path.clear();
        bot::ready = bot::planning = bot::used = false;
        if (!PlayLayer::init(level, a, b)) return false;
        bot::fake = PlayerObject::create(1, 1, this, m_objectLayer, false);
        bot::fake->setVisible(false);
        bot::fake->m_playEffects = false;
        m_objectLayer->addChild(bot::fake);
        return true;
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        bot::objects.clear();
        bot::goalX = 600.f;
        for (auto o : CCArrayExt<GameObject*>(m_objects)) {
            bot::goalX = std::max(bot::goalX, o->getPositionX() + 100.f);
            auto t = o->m_objectType;
            if (o->m_isNoTouch || t == T::Decoration) continue;
            if (o->m_isPassable && (t == T::Solid || t == T::Slope)) continue;
            bot::objects.push_back(o);
        }
        std::sort(bot::objects.begin(), bot::objects.end(),
            [](GameObject* x, GameObject* y) { return x->getPositionX() < y->getPositionX(); });
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        bot::tick = bot::cooldown = 0;
        if (bot::active()) bot::press(this, false);
        bot::held = false;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (bot::fake && player == bot::fake) {
            bot::fake->m_isDead = true;
            return;
        }
        bool old = m_isTestMode; // modo seguro: nao salva progresso
        if (bot::used) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
    }

    void levelComplete() {
        bool old = m_isTestMode;
        if (bot::used) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }

    void onQuit() {
        bot::fake = nullptr;
        bot::objects.clear();
        bot::stack.clear();
        bot::planning = false;
        PlayLayer::onQuit();
    }
};

class $modify(BotMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        auto menu = this->getChildByID("bottom-menu");
        if (!menu) return true;
        auto spr = CircleButtonSprite::create(
            CCLabelBMFont::create("BOT", "bigFont.fnt"), CircleBaseColor::Green, CircleBaseSize::MediumAlt);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(BotMenuLayer::onBot));
        btn->setID("bot-button"_spr);
        menu->addChild(btn);
        menu->updateLayout();
        return true;
    }

    void onBot(CCObject*) {
        bool now = !bot::on();
        Mod::get()->setSavedValue<bool>("enabled", now);
        Notification::create(now ? "Bot ativado" : "Bot desativado")->show();
    }
};
