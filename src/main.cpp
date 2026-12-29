#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <chrono>
#include <cmath>
#include <unordered_set>

using namespace geode::prelude;

// Busca em profundidade: joga, e ao morrer troca a decisao mais recente
// ainda nao testada. Estados ja explorados sao descartados.
struct Node { bool hold; bool tried; };

struct Bot {
    std::vector<Node> path;
    std::unordered_set<size_t> seen;
    int tick = 0, fresh = 0, step = 4, attempts = 0;
    float best = 0, fine = 1;
    bool dead = false, held = false, injecting = false, used = false, stuck = false;

    static bool on() { return Mod::get()->getSavedValue<bool>("enabled", false); }

    static bool active() {
        auto pl = PlayLayer::get();
        return pl && on() && !pl->m_isPracticeMode && !pl->m_isPlatformer;
    }

    static std::string key(GJGameLevel* l) {
        return fmt::format("macro-{}-{}", l->m_levelID.value(), std::string(l->m_levelName));
    }

    void clear() {
        path.clear(); seen.clear();
        tick = fresh = attempts = 0;
        best = 0; fine = 1;
        dead = held = stuck = used = false;
        step = 4; // comeca grosso (rapido) e refina se precisar
    }

    size_t state(PlayLayer* pl) {
        size_t h = tick;
        auto mix = [&](long long v) { h ^= std::hash<long long>{}(v) + 0x9e3779b9 + (h << 6) + (h >> 2); };
        auto add = [&](PlayerObject* p) {
            mix(std::llround(p->getPositionY() * 2 * fine));
            mix(std::llround(p->m_yVelocity * 8 * fine));
            mix(p->m_isUpsideDown | p->m_isShip << 1 | p->m_isBird << 2 | p->m_isBall << 3 |
                p->m_isDart << 4 | p->m_isRobot << 5 | p->m_isSpider << 6 | p->m_isSwing << 7 |
                p->m_isOnGround << 8 | p->m_isDashing << 9);
            mix(std::llround(p->m_vehicleSize * 10));
            mix(std::llround(p->m_playerSpeed * 100));
        };
        add(pl->m_player1);
        if (pl->m_gameState.m_isDualMode) add(pl->m_player2);
        mix(held);
        return h;
    }

    void backtrack(PlayLayer* pl) {
        best = std::max(best, static_cast<float>(pl->getCurrentPercent()));
        attempts++;
        while (!path.empty() && path.back().tried) path.pop_back();
        if (path.empty()) {
            // Nada encontrado: tenta de novo com precisao maior
            int minStep = Mod::get()->getSavedValue<bool>("max-precision", true) ? 1 : 2;
            if (step > minStep) step /= 2;
            else if (fine < 8) fine *= 2;
            else { stuck = true; return; }
            seen.clear(); fresh = 0;
            return;
        }
        path.back().hold = !path.back().hold;
        path.back().tried = true;
        fresh = (static_cast<int>(path.size()) - 1) * step;
    }
};

static Bot g_bot;

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool p1) {
        // Ignora toques enquanto o bot joga
        if (Bot::active() && !g_bot.injecting && button == 1) return;
        GJBaseGameLayer::handleButton(down, button, p1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto pl = PlayLayer::get();
        if (!isHalfTick && Bot::active() && static_cast<GJBaseGameLayer*>(pl) == this && !g_bot.dead) {
            auto& b = g_bot;
            b.used = true;
            int i = b.tick / b.step;
            if (b.tick % b.step == 0) {
                if (b.tick > b.fresh && !b.seen.insert(b.state(pl)).second) b.dead = true;
                else if (i >= static_cast<int>(b.path.size())) b.path.push_back({b.held, false});
            }
            if (!b.dead && i < static_cast<int>(b.path.size())) {
                bool want = b.path[i].hold;
                if (want != b.held) {
                    b.injecting = true;
                    this->handleButton(want, 1, true);
                    b.injecting = false;
                    b.held = want;
                }
                b.tick++;
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(BotPlayLayer, PlayLayer) {
    struct Fields { CCLabelBMFont* label = nullptr; };

    bool init(GJGameLevel* level, bool a, bool b) {
        g_bot.clear();
        // Carrega uma solucao salva deste level
        auto saved = Mod::get()->getSavedValue<std::string>(Bot::key(level), "");
        if (!saved.empty()) {
            g_bot.step = saved[0] - '0';
            for (size_t i = 1; i < saved.size(); i++) g_bot.path.push_back({saved[i] == '1', false});
            g_bot.fresh = static_cast<int>(g_bot.path.size()) * g_bot.step;
        }
        if (!PlayLayer::init(level, a, b)) return false;
        auto label = CCLabelBMFont::create("", "chatFont.fnt");
        label->setAnchorPoint({0, 1});
        label->setPosition({5, CCDirector::get()->getWinSize().height - 5});
        label->setScale(0.6f);
        this->addChild(label, 1000);
        m_fields->label = label;
        return true;
    }

    void resetLevel() {
        g_bot.tick = 0;
        g_bot.dead = g_bot.held = false;
        PlayLayer::resetLevel();
        // Solta o botao para toda tentativa comecar igual
        if (Bot::active()) {
            g_bot.injecting = true;
            this->handleButton(false, 1, true);
            g_bot.injecting = false;
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (Bot::active() && object != m_anticheatSpike) {
            g_bot.dead = true;
            return;
        }
        PlayLayer::destroyPlayer(player, object);
    }

    void levelComplete() {
        if (g_bot.used) {
            std::string out = std::to_string(g_bot.step);
            for (auto& n : g_bot.path) out += n.hold ? '1' : '0';
            Mod::get()->setSavedValue(Bot::key(m_level), out);
        }
        // Modo seguro: run do bot nao conta progresso nem estrelas
        bool old = m_isTestMode;
        if (g_bot.used) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }
};

class $modify(cocos2d::CCScheduler) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        if (!Bot::active() || pl->m_isPaused || pl->m_hasCompletedLevel || g_bot.stuck) {
            return CCScheduler::update(dt);
        }
        bool turbo = Mod::get()->getSavedValue<bool>("turbo", true);
        auto start = std::chrono::steady_clock::now();
        do {
            CCScheduler::update(turbo ? 1.f / 60.f : dt);
            pl = PlayLayer::get();
            if (!pl || pl->m_isPaused || pl->m_hasCompletedLevel) break;
            if (g_bot.dead) {
                g_bot.backtrack(pl);
                if (g_bot.stuck) break;
                pl->resetLevel();
            }
        } while (turbo && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(30));

        if (!pl) return;
        if (auto label = static_cast<BotPlayLayer*>(pl)->m_fields->label) {
            label->setString(fmt::format("Bot | tentativas {} | agora {:.2f}% | melhor {:.2f}% | passo {}{}",
                g_bot.attempts, static_cast<float>(pl->getCurrentPercent()), g_bot.best, g_bot.step, g_bot.stuck ? " | sem caminho" : "").c_str());
        }
    }
};

class BotPopup : public Popup {
    bool init() {
        if (!Popup::init(300, 200)) return false;
        this->setTitle("PathBot");
        row("Bot ativado", "enabled", false, 135, 0);
        row("Turbo (busca rapida)", "turbo", true, 100, 1);
        row("Precisao maxima", "max-precision", true, 65, 2);
        auto btn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Apagar solucoes"), this, menu_selector(BotPopup::onErase));
        btn->setPosition({150, 28});
        m_buttonMenu->addChild(btn);
        return true;
    }

    void row(char const* text, char const* id, bool def, float y, int tag) {
        auto t = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(BotPopup::onToggle), 0.8f);
        t->setPosition({45, y});
        t->setTag(tag);
        t->toggle(Mod::get()->getSavedValue<bool>(id, def));
        m_buttonMenu->addChild(t);
        auto label = CCLabelBMFont::create(text, "bigFont.fnt");
        label->setAnchorPoint({0, 0.5f});
        label->setScale(0.45f);
        label->setPosition({70, y});
        m_mainLayer->addChild(label);
    }

    void onToggle(CCObject* sender) {
        static char const* ids[] = {"enabled", "turbo", "max-precision"};
        auto t = static_cast<CCMenuItemToggler*>(sender);
        Mod::get()->setSavedValue<bool>(ids[t->getTag()], !t->isToggled());
    }

    void onErase(CCObject*) {
        std::vector<std::string> keys;
        for (auto const& v : Mod::get()->getSaveContainer()) {
            if (auto k = v.getKey(); k && k->starts_with("macro-")) keys.push_back(std::string(*k));
        }
        for (auto& k : keys) Mod::get()->setSavedValue<std::string>(k, "");
        Notification::create("Solucoes apagadas")->show();
    }

public:
    static BotPopup* create() {
        auto p = new BotPopup();
        if (p->init()) { p->autorelease(); return p; }
        delete p;
        return nullptr;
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

    void onBot(CCObject*) { BotPopup::create()->show(); }
};
