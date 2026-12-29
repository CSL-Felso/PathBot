#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <algorithm>
#include <vector>

using namespace geode::prelude;

namespace bot {
    struct Obj {
        GameObject* obj;
        CCRect rect;
        bool hazard;
        float radius;
        bool orb;
        bool padOrPortal;
    };
    struct Click { int at, hold; };
    struct Result { int steps, orbIn, orbOut; bool full; };

    bool isOrb(GameObjectType t) {
        return t == GameObjectType::YellowJumpRing || t == GameObjectType::PinkJumpRing ||
            t == GameObjectType::RedJumpRing || t == GameObjectType::GravityRing ||
            t == GameObjectType::GreenRing || t == GameObjectType::DropRing;
    }

    bool isPadOrPortal(GameObjectType t) {
        return t == GameObjectType::YellowJumpPad || t == GameObjectType::PinkJumpPad ||
            t == GameObjectType::RedJumpPad || t == GameObjectType::GravityPad ||
            t == GameObjectType::InverseGravityPortal || t == GameObjectType::NormalGravityPortal ||
            t == GameObjectType::ShipPortal || t == GameObjectType::CubePortal ||
            t == GameObjectType::BallPortal || t == GameObjectType::UfoPortal ||
            t == GameObjectType::WavePortal || t == GameObjectType::RobotPortal ||
            t == GameObjectType::SpiderPortal || t == GameObjectType::SwingPortal;
    }

    PlayerObject* fake = nullptr;
    std::vector<GameObject*> objects;
    std::vector<Obj> nearby;

    std::vector<GameObject*> usedOrbs;
    int orbForce = 100, tests = 0, bestSteps = 0;
    std::vector<Click> bestClicks;

    // Configuracoes padrao mais agressivas para Extreme Demons
    bool enabled = false;
    int horizon = 144, precision = 1, margin = 1, maxTests = 200;

    int tick = 0, pressAt = -1, releaseAt = -1, holdTime = 2;
    bool fakeDead = false, held = false, injecting = false, used = false;
    float dt = 1.0f / 240.0f;

    void loadSettings() {
        auto m = Mod::get();
        enabled = m->getSettingValue<bool>("enabled");
        horizon = m->getSettingValue<int64_t>("horizon");
        precision = std::max<int>(1, m->getSettingValue<int64_t>("precision"));
        margin = m->getSettingValue<int64_t>("margin");
        maxTests = std::max<int>(100, m->getSettingValue<int64_t>("max-tests"));
        orbForce = m->getSettingValue<int64_t>("orb-force");
    }

    bool active() {
        auto pl = PlayLayer::get();
        return enabled && pl && !pl->m_isPracticeMode && !pl->m_isPlatformer;
    }

    void copyState(PlayerObject* r) {
        auto f = fake;
        f->copyAttributes(r);
        f->setPosition(r->getPosition());
        f->setRotation(r->getRotation());
        f->setScale(r->getScale());
        f->m_position = r->m_position;
        f->m_yVelocity = r->m_yVelocity;
        f->m_gravity = r->m_gravity;
        f->m_gravityMod = r->m_gravityMod;
        f->m_playerSpeed = r->m_playerSpeed;
        f->m_speedMultiplier = r->m_speedMultiplier;
        f->m_accelerationOrSpeed = r->m_accelerationOrSpeed;
        f->m_vehicleSize = r->m_vehicleSize;
        f->m_isShip = r->m_isShip;
        f->m_isBird = r->m_isBird;
        f->m_isBall = r->m_isBall;
        f->m_isDart = r->m_isDart;
        f->m_isRobot = r->m_isRobot;
        f->m_isSpider = r->m_isSpider;
        f->m_isSwing = r->m_isSwing;
        f->m_isUpsideDown = r->m_isUpsideDown;
        f->m_isOnGround = r->m_isOnGround;
        f->m_jumpBuffered = r->m_jumpBuffered;
        f->m_wasJumpBuffered = r->m_wasJumpBuffered;
        f->m_stateJumpBuffered = r->m_stateJumpBuffered;
        f->m_maybeIsBoosted = r->m_maybeIsBoosted;
        f->m_maybeIsFalling = r->m_maybeIsFalling;
        f->m_holdingButtons = r->m_holdingButtons;
        f->m_isDead = false;
    }

    void gather(PlayerObject* real) {
        nearby.clear();
        float x = real->getPositionX();
        float end = x + horizon * 2 * 2.7f + 80.f;
        auto it = std::lower_bound(objects.begin(), objects.end(), x - 120.f,
            [](GameObject* o, float v) { return o->getPositionX() < v; });
        for (; it != objects.end() && (*it)->getPositionX() < end; ++it) {
            auto o = *it;
            if (o->m_isGroupDisabled) continue;
            auto t = o->m_objectType;
            bool hazard = t == GameObjectType::Hazard || t == GameObjectType::AnimatedHazard;
            float radius = 0;
            if (hazard && o->m_objectRadius > 0) {
                radius = o->m_objectRadius *
                    std::max(std::abs(o->getScaleX()), std::abs(o->getScaleY())) + 1.5f;
            }
            CCRect rect = o->getObjectRect();
            if (radius > 0) {
                auto c = o->getPosition();
                rect = CCRect(c.x - radius, c.y - radius, radius * 2, radius * 2);
            }
            nearby.push_back({o, rect, hazard, radius, isOrb(t), isPadOrPortal(t)});
        }
        std::sort(nearby.begin(), nearby.end(),
            [](Obj const& a, Obj const& b) { return a.rect.getMinX() < b.rect.getMinX(); });
    }

    void useOrb(GameObjectType t) {
        double up = fake->m_isUpsideDown ? -1.0 : 1.0;
        double v = 11.18 * orbForce / 100.0;
        if (fake->m_vehicleSize < 1.f) v *= 0.8;
        if (fake->m_isBall) v *= 0.7;
        if (t == GameObjectType::YellowJumpRing) fake->m_yVelocity = up * v;
        else if (t == GameObjectType::PinkJumpRing) fake->m_yVelocity = up * v * 0.72;
        else if (t == GameObjectType::RedJumpRing) fake->m_yVelocity = up * v * 1.38;
        else if (t == GameObjectType::DropRing) fake->m_yVelocity = -up * 15.0;
        else {
            fake->m_isUpsideDown = !fake->m_isUpsideDown;
            fake->m_yVelocity = t == GameObjectType::GravityRing ? up * v * 0.4 : -up * v;
        }
        fake->m_isOnGround = false;
    }

    void applyPadOrPortal(GameObjectType t) {
        double up = fake->m_isUpsideDown ? -1.0 : 1.0;
        if (t == GameObjectType::YellowJumpPad) fake->m_yVelocity = up * 11.18 * 1.25;
        else if (t == GameObjectType::PinkJumpPad) fake->m_yVelocity = up * 11.18 * 0.85;
        else if (t == GameObjectType::RedJumpPad) fake->m_yVelocity = up * 11.18 * 1.65;
        else if (t == GameObjectType::GravityPad) {
            fake->m_isUpsideDown = !fake->m_isUpsideDown;
            fake->m_yVelocity = -up * 4.5;
        } else if (t == GameObjectType::InverseGravityPortal) fake->m_isUpsideDown = true;
        else if (t == GameObjectType::NormalGravityPortal) fake->m_isUpsideDown = false;
        else if (t == GameObjectType::ShipPortal) fake->m_isShip = true;
        else if (t == GameObjectType::CubePortal) {
            fake->m_isShip = fake->m_isBall = fake->m_isBird = fake->m_isDart = false;
        } else if (t == GameObjectType::BallPortal) fake->m_isBall = true;
        else if (t == GameObjectType::UfoPortal) fake->m_isBird = true;
        else if (t == GameObjectType::WavePortal) fake->m_isDart = true;
        fake->m_isOnGround = false;
    }

    Result simulate(PlayerObject* real, std::vector<Click> const& clicks) {
        copyState(real);
        fakeDead = false;
        tests++;
        bool h = false, armed = false;
        size_t first = 0, next = 0;
        int limit = horizon + (clicks.empty() ? 0 : clicks.back().at);
        std::vector<GameObject*> touched = usedOrbs;
        GameObject* missed = nullptr;
        int orbIn = -1, orbOut = -1;
        auto end = [&](int i) {
            bool full = i == limit;
            if (i > bestSteps && !clicks.empty()) { bestSteps = i; bestClicks = clicks; }
            return Result{i, orbIn, orbOut, full};
        };

        for (int i = 0; i < limit; i++) {
            while (next < clicks.size() && i >= clicks[next].at + clicks[next].hold) next++;
            bool want = next < clicks.size() && i >= clicks[next].at;
            if (want != h) {
                if (want) fake->pushButton(PlayerButton::Jump);
                else fake->releaseButton(PlayerButton::Jump);
                h = armed = want;
            }
            fake->update(dt);
            fake->m_isOnGround = false;

            float half = 15.f * fake->m_vehicleSize;
            if (fake->getPositionY() - half <= 90.f) {
                fake->setPosition({fake->getPositionX(), 90.f + half});
                fake->m_yVelocity = 0;
                fake->m_isOnGround = true;
            }
            if (fake->getPositionY() > 2500.f) return end(i);

            auto mine = fake->getObjectRect();
            while (first < nearby.size() && nearby[first].rect.getMaxX() < mine.getMinX() - 30.f) first++;

            for (size_t j = first; j < nearby.size(); j++) {
                auto const& o = nearby[j];
                if (o.rect.getMinX() > mine.getMaxX()) break;
                if (!mine.intersectsRect(o.rect)) continue;

                if (o.padOrPortal) {
                    bool done = std::find(touched.begin(), touched.end(), o.obj) != touched.end();
                    if (!done) {
                        applyPadOrPortal(o.obj->m_objectType);
                        touched.push_back(o.obj);
                    }
                    continue;
                }
                if (o.orb) {
                    bool done = std::find(touched.begin(), touched.end(), o.obj) != touched.end();
                    if (done) continue;
                    if (armed) {
                        useOrb(o.obj->m_objectType);
                        armed = false;
                        touched.push_back(o.obj);
                        if (o.obj == missed) { missed = nullptr; orbIn = orbOut = -1; }
                        mine = fake->getObjectRect();
                    } else {
                        if (!missed) { missed = o.obj; orbIn = i; }
                        if (o.obj == missed) orbOut = i;
                    }
                    continue;
                }
                if (o.radius > 0) {
                    auto c = o.obj->getPosition();
                    float px = std::clamp(c.x, mine.getMinX(), mine.getMaxX());
                    float py = std::clamp(c.y, mine.getMinY(), mine.getMaxY());
                    if (ccpDistance(c, ccp(px, py)) <= o.radius) return end(i);
                    continue;
                }
                if (o.hazard) return end(i);
                fake->collidedWithObject(dt, o.obj, o.rect, false);
                if (fakeDead) return end(i);

                auto pos = fake->getPosition();
                float s = fake->m_vehicleSize;
                CCRect inner(pos.x - 4.5f * s, pos.y - 4.5f * s, 9.f * s, 9.f * s);
                if (fake->m_isDart || inner.intersectsRect(o.rect)) return end(i);
                mine = fake->getObjectRect();
            }
        }
        return end(limit);
    }

    bool extend(PlayerObject* real, std::vector<Click>& c, Result r) {
        if (r.orbIn < 0 || c.size() >= 3) return false;
        int t = r.orbIn;
        if (!c.empty()) t = std::max(t, c.back().at + c.back().hold + 1);
        int from = -1, to = -1;
        for (; t <= r.orbOut && tests < maxTests; t += 1) {
            c.push_back({t, 2});
            auto next = simulate(real, c);
            if (next.full) {
                if (from < 0) from = t;
                to = t;
            } else if (from >= 0) {
                c.pop_back();
                break;
            } else if (extend(real, c, next)) {
                return true;
            }
            c.pop_back();
        }
        if (from < 0) return false;
        c.push_back({(from + to) / 2, 2});
        return true;
    }

    void schedule(Click c) {
        pressAt = tick + c.at;
        holdTime = c.hold;
    }

    void think(PlayerObject* real) {
        gather(real);
        tests = 0;
        bestClicks.clear();
        std::vector<Click> c;
        auto base = simulate(real, c);
        if (base.full) return;
        int death = base.steps;
        bestSteps = death;

        if (extend(real, c, base)) return schedule(c.front());

        bool holdModes = real->m_isShip || real->m_isDart || real->m_isRobot || real->m_isSwing;
        std::vector<int> holds = holdModes ? std::vector<int>{4, 12, 25, 45} : std::vector<int>{2};

        for (int d = std::max(death - 1, 0); tests < maxTests; d = std::max(d - precision, 0)) {
            for (int hold : holds) {
                c = {{d, hold}};
                auto r = simulate(real, c);
                if (r.full) {
                    int early = std::max(d - margin, 0);
                    if (simulate(real, {{early, hold}}).full) d = early;
                    return schedule({d, hold});
                }
                if (extend(real, c, r)) return schedule(c.front());
            }
            if (d == 0) break;
        }
        if (!bestClicks.empty()) schedule(bestClicks.front());
    }

    void press(GJBaseGameLayer* layer, bool down) {
        injecting = true;
        layer->handleButton(down, 1, true);
        injecting = false;
        held = down;
    }

    void step(GJBaseGameLayer* layer, PlayerObject* player, float delta) {
        used = true;
        if (delta > 0.0f) dt = delta;
        if (releaseAt >= 0 && tick >= releaseAt) {
            press(layer, false);
            releaseAt = -1;
        }
        // Recalcula a cada 2 passos (cubo) ou todo passo (ship/wave)
        int interval = (player->m_isShip || player->m_isDart) ? 1 : 2;
        if (!held && pressAt < 0 && tick % interval == 0) think(player);

        if (pressAt >= 0 && tick >= pressAt) {
            press(layer, true);
            releaseAt = tick + holdTime;
            pressAt = -1;
        }
        if (held) {
            auto rect = player->getObjectRect();
            for (auto const& o : nearby) {
                if ((o.orb || o.padOrPortal) && rect.intersectsRect(o.rect)) usedOrbs.push_back(o.obj);
            }
        }
        tick++;
    }
}

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool p1) {
        if (bot::active() && !bot::injecting && button == 1) return;
        GJBaseGameLayer::handleButton(down, button, p1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto pl = PlayLayer::get();
        if (!isHalfTick && bot::fake && bot::active() &&
            static_cast<GJBaseGameLayer*>(pl) == this && !pl->m_player1->m_isDead) {
            bot::step(this, pl->m_player1, dt);
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(PlayLayer) {
    bool init(GJGameLevel* level, bool a, bool b) {
        bot::fake = nullptr;
        bot::objects.clear();
        bot::used = false;
        bot::loadSettings();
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
        for (auto obj : CCArrayExt<GameObject*>(m_objects)) {
            auto t = obj->m_objectType;
            if (obj->m_isNoTouch || (obj->m_isPassable && !bot::isOrb(t) && !bot::isPadOrPortal(t))) continue;
            if (t == GameObjectType::Solid || t == GameObjectType::Breakable ||
                t == GameObjectType::Hazard || t == GameObjectType::AnimatedHazard ||
                bot::isOrb(t) || bot::isPadOrPortal(t)) {
                bot::objects.push_back(obj);
            }
        }
        std::sort(bot::objects.begin(), bot::objects.end(),
            [](GameObject* x, GameObject* y) { return x->getPositionX() < y->getPositionX(); });
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        bot::loadSettings();
        bot::tick = 0;
        bot::usedOrbs.clear();
        bot::pressAt = -1;
        bot::releaseAt = -1;
        bot::held = false;
        if (bot::active()) bot::press(this, false);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (player == bot::fake) {
            bot::fakeDead = true;
            return;
        }
        bool old = m_isTestMode;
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
        bot::nearby.clear();
        bot::usedOrbs.clear();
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
        openSettingsPopup(Mod::get());
    }
};
