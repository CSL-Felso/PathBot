#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <algorithm>
#include <bit>

using namespace geode::prelude;

// Bot preditivo: a cada poucos passos, simula o futuro num jogador invisivel
// e so muda o plano se o atual for morrer. Nao grava nada e nao precisa morrer.
// Limites: nao preve orbs, pads, portais, slopes, dual nem objetos moveis.
namespace bot {
    constexpr int SEGMENTS = 8;
    int segLen = 18; // passos por decisao (menor na wave)

    PlayerObject* fake = nullptr;
    std::vector<GameObject*> objects; // solidos e perigos, ordenados por X
    std::vector<unsigned> masks;      // planos, do mais simples ao mais complexo
    unsigned plan = 0;
    int age = 0;                      // quantos passos do plano ja foram usados
    bool fakeDead = false, held = false, injecting = false, used = false;
    float dt = 0.25f;

    bool on() { return Mod::get()->getSavedValue<bool>("enabled", false); }

    bool active() {
        auto pl = PlayLayer::get();
        return pl && on() && !pl->m_isPracticeMode && !pl->m_isPlatformer;
    }

    bool wants(unsigned mask, int step) {
        int seg = std::min(step / segLen, SEGMENTS - 1);
        return mask >> seg & 1;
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

    // Devolve quantos passos o jogador sobrevive seguindo o plano
    int simulate(PlayerObject* real, unsigned mask, int offset) {
        copyState(real);
        fakeDead = false;
        bool h = held;

        float x = real->getPositionX();
        auto it = std::lower_bound(objects.begin(), objects.end(), x - 120.f,
            [](GameObject* o, float v) { return o->getPositionX() < v; });
        std::vector<GameObject*> near;
        for (; it != objects.end() && (*it)->getPositionX() < x + 700.f; ++it) {
            if (!(*it)->m_isGroupDisabled) near.push_back(*it);
        }

        for (int i = 0; i < SEGMENTS * segLen; i++) {
            bool want = wants(mask, offset + i);
            if (want != h) {
                if (want) fake->pushButton(PlayerButton::Jump);
                else fake->releaseButton(PlayerButton::Jump);
                h = want;
            }
            fake->update(dt);
            fake->m_isOnGround = false;

            // Chao do level (topo em y = 90)
            float half = 15.f * fake->m_vehicleSize;
            if (fake->getPositionY() - half <= 90.f) {
                fake->setPosition({fake->getPositionX(), 90.f + half});
                fake->m_yVelocity = 0;
                fake->m_isOnGround = true;
            }
            if (fake->getPositionY() > 2500.f) return i;

            auto mine = fake->getObjectRect();
            for (auto obj : near) {
                auto rect = obj->getObjectRect();
                if (!mine.intersectsRect(rect)) continue;
                auto type = obj->m_objectType;
                if (type == GameObjectType::Hazard || type == GameObjectType::AnimatedHazard) {
                    if (obj->m_objectRadius > 0) { // serras sao circulos
                        float r = obj->m_objectRadius * obj->getScale() + half;
                        if (ccpDistance(obj->getPosition(), fake->getPosition()) > r) continue;
                    }
                    return i;
                }
                fake->collidedWithObject(dt, obj, rect, false);
                if (fakeDead) return i;
                // Batida de lado/cabeca: o bloco entrou no miolo do jogador.
                // Na wave, qualquer toque em bloco mata.
                auto pos = fake->getPosition();
                float s = fake->m_vehicleSize;
                CCRect inner(pos.x - 4.5f * s, pos.y - 4.5f * s, 9.f * s, 9.f * s);
                if (fake->m_isDart || inner.intersectsRect(rect)) return i;
                mine = fake->getObjectRect();
            }
        }
        return SEGMENTS * segLen;
    }

    void think(PlayerObject* real) {
        segLen = real->m_isDart ? 6 : 18;
        int horizon = SEGMENTS * segLen;
        // O plano atual ainda serve? Entao nao mexe.
        int best = simulate(real, plan, age);
        if (best == horizon) return;

        unsigned bestMask = plan;
        int bestAge = age;
        for (auto m : masks) {
            int n = simulate(real, m, 0);
            if (n > best) { best = n; bestMask = m; bestAge = 0; }
            if (n == horizon) break;
        }
        plan = bestMask;
        age = bestAge;
    }

    void press(GJBaseGameLayer* layer, bool down) {
        injecting = true;
        layer->handleButton(down, 1, true);
        injecting = false;
        held = down;
    }
}

class $modify(PlayerObject) {
    void update(float delta) {
        auto pl = PlayLayer::get();
        if (pl && pl->m_player1 == this) bot::dt = delta; // passo real da fisica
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
            bot::used = true;
            if (bot::age % (pl->m_player1->m_isDart ? 2 : 4) == 0) bot::think(pl->m_player1);
            bool want = bot::wants(bot::plan, bot::age);
            if (want != bot::held) bot::press(this, want);
            bot::age++;
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(PlayLayer) {
    bool init(GJGameLevel* level, bool a, bool b) {
        bot::fake = nullptr;
        bot::objects.clear();
        bot::used = false;
        if (!PlayLayer::init(level, a, b)) return false;

        bot::fake = PlayerObject::create(1, 1, this, m_objectLayer, false);
        bot::fake->setVisible(false);
        bot::fake->m_playEffects = false;
        m_objectLayer->addChild(bot::fake);

        if (bot::masks.empty()) {
            for (unsigned m = 0; m < (1u << bot::SEGMENTS); m++) bot::masks.push_back(m);
            // Menos trocas de botao primeiro
            std::stable_sort(bot::masks.begin(), bot::masks.end(), [](unsigned x, unsigned y) {
                return std::popcount(x ^ (x << 1)) < std::popcount(y ^ (y << 1));
            });
        }
        return true;
    }

    // Os objetos ja estao todos carregados aqui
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
        bot::plan = 0;
        bot::age = 0;
        bot::held = false;
        if (bot::active()) bot::press(this, false);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // Morte do jogador simulado nao afeta o jogo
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
