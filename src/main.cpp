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

// Bot preditivo: so pula quando ficar parado mataria, e procura um pulo seguro.
// Limites: nao preve orbs, pads, portais, slopes, dual nem objetos em movimento.
namespace bot {
    struct Obj {
        GameObject* obj;
        CCRect rect;
        bool hazard;
        float radius;
    };

    PlayerObject* fake = nullptr;
    std::vector<GameObject*> objects; // ordenados por X
    std::vector<Obj> nearby;          // reaproveitado, evita alocar toda hora

    // Configuracoes (lidas uma vez por tentativa, nao a cada passo)
    bool enabled = false;
    int horizon = 144, precision = 4, margin = 4, maxTests = 40;

    int tick = 0, pressAt = -1, releaseAt = -1, holdTime = 2;
    bool fakeDead = false, held = false, injecting = false, used = false;
    float dt = 0.25f;

    void loadSettings() {
        auto m = Mod::get();
        enabled = m->getSettingValue<bool>("enabled");
        horizon = m->getSettingValue<int64_t>("horizon");
        precision = m->getSettingValue<int64_t>("precision");
        margin = m->getSettingValue<int64_t>("margin");
        maxTests = m->getSettingValue<int64_t>("max-tests");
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

    // Pega so os objetos que o jogador consegue alcancar nesta busca
    void gather(PlayerObject* real) {
        nearby.clear();
        float x = real->getPositionX();
        // ~2.7 unidades por passo cobre ate a velocidade maxima
        float end = x + horizon * 2 * 2.7f + 60.f;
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
            nearby.push_back({o, rect, hazard, radius});
        }
        std::sort(nearby.begin(), nearby.end(),
            [](Obj const& a, Obj const& b) { return a.rect.getMinX() < b.rect.getMinX(); });
    }

    // Quantos passos sobrevive apertando no passo "delay" (-1 = nunca apertar)
    int simulate(PlayerObject* real, int delay, int hold, int limit) {
        copyState(real);
        fakeDead = false;
        bool h = false;
        size_t first = 0; // objetos que ja ficaram para tras

        for (int i = 0; i < limit; i++) {
            bool want = delay >= 0 && i >= delay && i < delay + hold;
            if (want != h) {
                if (want) fake->pushButton(PlayerButton::Jump);
                else fake->releaseButton(PlayerButton::Jump);
                h = want;
            }
            fake->update(dt);
            fake->m_isOnGround = false;

            float half = 15.f * fake->m_vehicleSize;
            if (fake->getPositionY() - half <= 90.f) {
                fake->setPosition({fake->getPositionX(), 90.f + half});
                fake->m_yVelocity = 0;
                fake->m_isOnGround = true;
            }
            if (fake->getPositionY() > 2500.f) return i;

            auto mine = fake->getObjectRect();
            while (first < nearby.size() && nearby[first].rect.getMaxX() < mine.getMinX() - 30.f) first++;

            for (size_t j = first; j < nearby.size(); j++) {
                auto const& o = nearby[j];
                if (o.rect.getMinX() > mine.getMaxX()) break; // o resto esta longe
                if (!mine.intersectsRect(o.rect)) continue;

                if (o.radius > 0) { // serras sao circulos
                    auto c = o.obj->getPosition();
                    float px = std::clamp(c.x, mine.getMinX(), mine.getMaxX());
                    float py = std::clamp(c.y, mine.getMinY(), mine.getMaxY());
                    if (ccpDistance(c, ccp(px, py)) <= o.radius) return i;
                    continue;
                }
                if (o.hazard) return i;
                fake->collidedWithObject(dt, o.obj, o.rect, false);
                if (fakeDead) return i;

                auto pos = fake->getPosition();
                float s = fake->m_vehicleSize;
                CCRect inner(pos.x - 4.5f * s, pos.y - 4.5f * s, 9.f * s, 9.f * s);
                if (fake->m_isDart || inner.intersectsRect(o.rect)) return i;
                mine = fake->getObjectRect();
            }
        }
        return limit;
    }

    void schedule(int delay, int hold) {
        pressAt = tick + delay;
        holdTime = hold;
    }

    void think(PlayerObject* real) {
        gather(real);
        int death = simulate(real, -1, 0, horizon);
        if (death == horizon) return; // nao precisa pular

        // Cubo, bola, aranha e UFO: um toque. Outros modos: testa segurar.
        bool holdModes = real->m_isShip || real->m_isDart || real->m_isRobot || real->m_isSwing;
        std::vector<int> holds = holdModes ? std::vector<int>{6, 20, 50} : std::vector<int>{2};

        int best = death, bestDelay = -1, bestHold = 2, tests = 0;
        // Do pulo mais tardio para o mais cedo
        for (int d = std::max(death - 1, 0); tests < maxTests; d = std::max(d - precision, 0)) {
            for (int hold : holds) {
                int n = simulate(real, d, hold, d + horizon);
                tests++;
                if (n == d + horizon) {
                    // Adianta um pouco para nao pular no limite
                    int early = std::max(d - margin, 0);
                    if (simulate(real, early, hold, early + horizon) == early + horizon) d = early;
                    schedule(d, hold);
                    return;
                }
                if (n > best) { best = n; bestDelay = d; bestHold = hold; }
            }
            if (d == 0) break;
        }
        // Nenhum 100% seguro: usa o que sobrevive mais
        if (bestDelay >= 0) schedule(bestDelay, bestHold);
    }

    void press(GJBaseGameLayer* layer, bool down) {
        injecting = true;
        layer->handleButton(down, 1, true);
        injecting = false;
        held = down;
    }

    void step(GJBaseGameLayer* layer, PlayerObject* player) {
        used = true;
        if (releaseAt >= 0 && tick >= releaseAt) {
            press(layer, false);
            releaseAt = -1;
        }
        // So calcula a cada 8 passos (4 na nave/wave) e sem pulo ja marcado
        int interval = (player->m_isShip || player->m_isDart) ? 4 : 8;
        if (!held && pressAt < 0 && tick % interval == 0) think(player);

        if (pressAt >= 0 && tick >= pressAt) {
            press(layer, true);
            releaseAt = tick + holdTime;
            pressAt = -1;
        }
        tick++;
    }
}

class $modify(PlayerObject) {
    void update(float delta) {
        auto pl = PlayLayer::get();
        if (pl && pl->m_player1 == this) bot::dt = delta;
        PlayerObject::update(delta);
    }
};

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool p1) {
        if (bot::active() && !bot::injecting && button == 1) return;
        GJBaseGameLayer::handleButton(down, button, p1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto pl = PlayLayer::get();
        if (!isHalfTick && bot::fake && bot::active() &&
            static_cast<GJBaseGameLayer*>(pl) == this && !pl->m_player1->m_isDead) {
            bot::step(this, pl->m_player1);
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
            if (obj->m_isNoTouch || obj->m_isPassable) continue;
            auto t = obj->m_objectType;
            if (t == GameObjectType::Solid || t == GameObjectType::Breakable ||
                t == GameObjectType::Hazard || t == GameObjectType::AnimatedHazard) {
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
        // Modo seguro: run do bot nao salva progresso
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
