#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <Geode/ui/Popup.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <unordered_set>

using namespace geode::prelude;

// Bot por busca: testa caminhos NO PROPRIO JOGO (fisica real: orbs, pads,
// portais, slopes, dual, objetos moveis), volta quando morre e tenta outro.
// Quando chega ao fim, desenha a rota inteira e joga em velocidade normal.
namespace bot {
    using Clock = std::chrono::steady_clock;

    struct Node {
        int tick;     // passo da fisica em que a decisao vale
        int len;      // passos ate a proxima decisao
        bool value;   // segurando ou nao
        bool flipped; // as duas opcoes ja foram tentadas?
    };

    std::vector<Node> nodes;             // caminho atual (pilha da busca)
    std::unordered_set<uint64_t> visited; // estados que nao precisam ser repetidos
    std::vector<GameObject*> orbs;
    std::vector<CCPoint> trail, route;   // tentativa atual e melhor rota

    int tick = 0, cursor = 0, best = 0, tries = 0, stale = 0, jump = 0, res = 0;
    float bestPct = 0.f;
    bool held = false, injecting = false, dead = false, won = false;
    bool solved = false, exhausted = false, routeDirty = false;
    std::filesystem::path file;
    CCDrawNode* line = nullptr;
    CCLabelBMFont* label = nullptr;
    Clock::time_point lastSave, lastDraw;

    bool on() { return Mod::get()->getSavedValue<bool>("enabled", false); }

    bool showLine() { return Mod::get()->getSavedValue<bool>("show-line", true); }
    int speed() { return Mod::get()->getSavedValue<int>("speed", 1); }         // 0 a 2
    int precision() { return Mod::get()->getSavedValue<int>("precision", 0); } // 0 a 2

    bool active(PlayLayer* pl) {
        return pl && on() && !pl->m_isPracticeMode && !pl->m_isPlatformer;
    }

    // ---------- salvar e continuar depois ----------
    void save() {
        if (file.empty() || nodes.empty()) return;
        std::ofstream out(file);
        out << solved << ' ' << res << ' ' << nodes.size() << '\n';
        for (auto& n : nodes) {
            out << n.tick << ' ' << n.len << ' ' << n.value << ' ' << n.flipped << '\n';
        }
        out << route.size() << '\n';
        for (auto& p : route) out << p.x << ' ' << p.y << '\n';
    }

    void load(GJGameLevel* level) {
        nodes.clear(); visited.clear(); orbs.clear(); trail.clear(); route.clear();
        tick = cursor = best = tries = stale = jump = res = 0;
        bestPct = 0.f;
        held = dead = won = solved = exhausted = routeDirty = false;
        line = nullptr;
        label = nullptr;

        int id = level->m_levelID.value();
        std::string name = id ? std::to_string(id) : "editor_" + std::string(level->m_levelName);
        file = Mod::get()->getSaveDir() / ("rota_" + name + ".txt");

        std::ifstream in(file);
        size_t count = 0;
        if (!(in >> solved >> res >> count)) {
            solved = false;
            res = precision();
            return;
        }
        for (size_t i = 0; i < count; i++) {
            Node n;
            if (!(in >> n.tick >> n.len >> n.value >> n.flipped)) break;
            nodes.push_back(n);
        }
        if (in >> count) {
            for (size_t i = 0; i < count; i++) {
                float x, y;
                if (!(in >> x >> y)) break;
                route.push_back(ccp(x, y));
            }
        }
        routeDirty = !route.empty();
        res = std::max(res, precision());
    }

    // ---------- calculos ----------
    bool orbNear(PlayerObject* p) {
        auto pos = p->getPosition();
        auto it = std::lower_bound(orbs.begin(), orbs.end(), pos.x - 60.f,
            [](GameObject* o, float v) { return o->getPositionX() < v; });
        for (; it != orbs.end() && (*it)->getPositionX() < pos.x + 60.f; ++it) {
            if (std::abs((*it)->getPositionY() - pos.y) < 75.f) return true;
        }
        return false;
    }

    // De quanto em quanto tempo decidir (240 passos = 1 segundo)
    int stepLength(PlayerObject* p) {
        int len = 4;
        if (p->m_isShip || p->m_isBird || p->m_isSwing) len = 6;
        if (p->m_isDart) len = 2;       // wave precisa de muita precisao
        if (orbNear(p)) len = 2;        // momento exato do clique na orb
        return std::max(1, len >> res); // refina se nao achar caminho
    }

    uint64_t stateKey(PlayLayer* pl) {
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](long long v) { h = (h ^ static_cast<uint64_t>(v)) * 1099511628211ull; };
        double q = res + 1;
        auto add = [&](PlayerObject* p) {
            mix(std::llround(p->getPositionX() * q));
            mix(std::llround(p->getPositionY() * 4.0 * q));
            mix(std::llround(p->m_yVelocity * 20.0 * q));
            mix(std::llround(p->m_vehicleSize * 10.0));
            mix(std::llround(p->m_playerSpeed * 100.0));
            mix(p->m_isShip | p->m_isBird << 1 | p->m_isBall << 2 | p->m_isDart << 3 |
                p->m_isRobot << 4 | p->m_isSpider << 5 | p->m_isSwing << 6 |
                p->m_isUpsideDown << 7 | p->m_isOnGround << 8 | p->m_isDashing << 9);
        };
        mix(tick);
        mix(held);
        add(pl->m_player1);
        if (pl->m_gameState.m_isDualMode) add(pl->m_player2);
        return h;
    }

    void press(GJBaseGameLayer* layer, bool down) {
        injecting = true;
        layer->handleButton(down, 1, true);
        injecting = false;
        held = down;
    }

    // Um passo da fisica: repete o caminho salvo ou cria uma decisao nova
    void step(PlayLayer* pl) {
        if (dead || won || exhausted) return;
        bool want = held;
        if (cursor < static_cast<int>(nodes.size())) {
            if (nodes[cursor].tick <= tick) want = nodes[cursor++].value;
        } else if (!solved && (nodes.empty() || tick >= nodes.back().tick + nodes.back().len)) {
            if (visited.size() > 3000000) visited.clear();
            if (!visited.insert(stateKey(pl)).second) {
                dead = true; // estado ja testado, nem precisa continuar
                return;
            }
            nodes.push_back({tick, stepLength(pl->m_player1), held, false});
            cursor++;
        }
        if (want != held) press(pl, want);
        if (tick % 4 == 0) trail.push_back(pl->m_player1->getPosition());
        tick++;
    }

    bool backtrack(int extra) {
        // decisoes depois da morte nao tiveram efeito
        while (!nodes.empty() && nodes.back().tick >= tick) nodes.pop_back();
        while (extra-- > 0 && nodes.size() > 1) nodes.pop_back();
        while (!nodes.empty() && nodes.back().flipped) nodes.pop_back();
        if (nodes.empty()) return false;
        nodes.back().value = !nodes.back().value;
        nodes.back().flipped = true;
        return true;
    }

    // Chamado fora da fisica, depois de morrer ou vencer
    void finishAttempt(PlayLayer* pl) {
        if (dead) {
            tries++;
            solved = false;
            bestPct = std::max(bestPct, static_cast<float>(pl->getCurrentPercent()));
            if (tick > best) {
                best = tick;
                route = trail;
                routeDirty = true;
                stale = jump = 0;
            } else {
                stale++;
            }
            // Travou? O erro esta mais atras: volta cada vez mais longe
            int extra = 0;
            if (stale >= 150) {
                jump = jump ? std::min(jump * 2, 1000) : 8;
                extra = jump;
                stale = 0;
            }
            if (!backtrack(extra)) {
                nodes.clear();
                visited.clear();
                best = stale = jump = 0;
                if (res < 2) res++;
                else {
                    exhausted = true;
                    Notification::create("Bot: nao achei caminho")->show();
                }
            }
        } else if (won) {
            solved = true;
            route = trail;
            routeDirty = true;
            save();
            Notification::create("Rota completa!")->show();
        }
        pl->resetLevel();
    }

    // Linha da rota, texto de progresso e salvamento automatico
    void refresh(PlayLayer* pl) {
        if (!pl->m_objectLayer) return;
        if (!label) {
            auto win = CCDirector::sharedDirector()->getWinSize();
            label = CCLabelBMFont::create("", "bigFont.fnt");
            label->setScale(0.35f);
            label->setPosition({win.width / 2, win.height - 30});
            pl->addChild(label, 1000);
        }
        if (!line) {
            line = CCDrawNode::create();
            pl->m_objectLayer->addChild(line, 1000);
            routeDirty = !route.empty();
        }
        line->setVisible(showLine());
        auto now = Clock::now();
        if (routeDirty && (solved || now - lastDraw > std::chrono::seconds(2))) {
            line->clear();
            for (size_t i = 1; i < route.size(); i++) {
                if (ccpDistance(route[i - 1], route[i]) > 90.f) continue; // teleporte
                line->drawSegment(route[i - 1], route[i], 1.f, ccc4f(0.f, 1.f, 0.3f, 0.8f));
            }
            routeDirty = false;
            lastDraw = now;
        }
        std::string text = solved ? "Jogando a rota"
            : exhausted ? "Sem caminho"
            : fmt::format("Calculando: {:.1f}% - tentativa {}", bestPct, tries);
        label->setString(text.c_str());
        if (!solved && now - lastSave > std::chrono::seconds(10)) {
            save();
            lastSave = now;
        }
    }
}

// Enquanto calcula, roda varios quadros do jogo para cada quadro desenhado
class $modify(CCScheduler) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        if (!bot::active(pl)) return CCScheduler::update(dt);

        if (bot::solved || bot::exhausted) {
            CCScheduler::update(dt);
        } else {
            // Fluido, Normal ou Turbo: tempo de calculo por quadro
            int ms = bot::speed() == 0 ? 16 : bot::speed() == 1 ? 40 : 100;
            auto start = bot::Clock::now();
            do {
                int before = bot::tick;
                CCScheduler::update(1.f / 60.f);
                if (PlayLayer::get() != pl) break;
                if (bot::dead || bot::won) bot::finishAttempt(pl);
                else if (bot::tick == before) break; // pausado ou carregando
            } while (!bot::solved && !bot::exhausted &&
                     bot::Clock::now() - start < std::chrono::milliseconds(ms));
        }

        pl = PlayLayer::get();
        if (!bot::active(pl)) return;
        if (bot::dead || bot::won) bot::finishAttempt(pl);
        bot::refresh(pl);
    }
};

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool p1) {
        if (bot::active(PlayLayer::get()) && !bot::injecting && button == 1) return;
        GJBaseGameLayer::handleButton(down, button, p1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto pl = PlayLayer::get();
        if (!isHalfTick && bot::active(pl) && static_cast<GJBaseGameLayer*>(pl) == this) {
            bot::step(pl);
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(PlayLayer) {
    bool init(GJGameLevel* level, bool a, bool b) {
        bot::load(level);
        return PlayLayer::init(level, a, b);
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        bot::orbs.clear();
        for (auto obj : CCArrayExt<GameObject*>(m_objects)) {
            switch (obj->m_objectID) {
                case 36: case 84: case 141: case 1022: case 1330: case 1333:
                case 1594: case 1704: case 1751: case 3004: case 3027:
                    bot::orbs.push_back(obj);
                    break;
                default: break;
            }
        }
        std::sort(bot::orbs.begin(), bot::orbs.end(),
            [](GameObject* x, GameObject* y) { return x->getPositionX() < y->getPositionX(); });
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        bot::tick = bot::cursor = 0;
        bot::dead = bot::won = false;
        bot::trail.clear();
        bot::held = false;
        if (bot::active(this)) bot::press(this, false);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (object != m_anticheatSpike && bot::active(this)) {
            if (!bot::won) bot::dead = true; // sem animacao, reinicia na hora
            return;
        }
        PlayLayer::destroyPlayer(player, object);
    }

    void levelComplete() {
        if (!bot::active(this)) return PlayLayer::levelComplete();
        if (!bot::solved) {
            if (!bot::dead) bot::won = true;
            return;
        }
        // Modo seguro: o bot nao salva progresso
        bool old = m_isTestMode;
        m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }

    void onQuit() {
        if (bot::on()) bot::save();
        bot::orbs.clear();
        bot::line = nullptr;
        bot::label = nullptr;
        PlayLayer::onQuit();
    }
};

// Menu de configuracoes (aberto pelo botao BOT)
class BotPopup : public geode::Popup {
    CCLabelBMFont* m_speedText = nullptr;
    CCLabelBMFont* m_precisionText = nullptr;

public:
    static BotPopup* create() {
        auto popup = new BotPopup;
        if (popup->init()) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }

protected:
    CCLabelBMFont* addText(char const* text, float y) {
        auto label = CCLabelBMFont::create(text, "bigFont.fnt");
        label->setAnchorPoint({0.f, 0.5f});
        label->setScale(0.45f);
        label->setPosition({25.f, y});
        m_mainLayer->addChild(label);
        return label;
    }

    void addToggle(char const* text, float y, bool value, SEL_MenuHandler callback) {
        addText(text, y);
        auto toggle = CCMenuItemToggler::createWithStandardSprites(this, callback, 0.7f);
        toggle->toggle(value);
        toggle->setPosition({270.f, y});
        m_buttonMenu->addChild(toggle);
    }

    void addButton(char const* text, CCPoint pos, SEL_MenuHandler callback) {
        auto spr = ButtonSprite::create(text);
        spr->setScale(0.6f);
        auto btn = CCMenuItemSpriteExtra::create(spr, this, callback);
        btn->setPosition(pos);
        m_buttonMenu->addChild(btn);
    }

    void updateTexts() {
        static char const* speeds[] = {"Fluido", "Normal", "Turbo"};
        static char const* levels[] = {"Normal", "Alta", "Maxima"};
        m_speedText->setString(fmt::format("Calculo: {}", speeds[bot::speed()]).c_str());
        m_precisionText->setString(fmt::format("Precisao: {}", levels[bot::precision()]).c_str());
    }

    bool init() {
        if (!Popup::init(320.f, 240.f)) return false;
        this->setTitle("Config do Bot");

        addToggle("Bot ligado", 180.f, bot::on(), menu_selector(BotPopup::onEnabled));
        addToggle("Mostrar rota", 145.f, bot::showLine(), menu_selector(BotPopup::onLine));
        m_speedText = addText("", 110.f);
        addButton("Mudar", {265.f, 110.f}, menu_selector(BotPopup::onSpeed));
        m_precisionText = addText("", 75.f);
        addButton("Mudar", {265.f, 75.f}, menu_selector(BotPopup::onPrecision));
        addButton("Apagar rotas", {160.f, 30.f}, menu_selector(BotPopup::onDelete));
        updateTexts();
        return true;
    }

    // isToggled ainda tem o valor antigo quando o callback roda
    void onEnabled(CCObject* sender) {
        bool value = !static_cast<CCMenuItemToggler*>(sender)->isToggled();
        Mod::get()->setSavedValue<bool>("enabled", value);
    }

    void onLine(CCObject* sender) {
        bool value = !static_cast<CCMenuItemToggler*>(sender)->isToggled();
        Mod::get()->setSavedValue<bool>("show-line", value);
    }

    void onSpeed(CCObject*) {
        Mod::get()->setSavedValue<int>("speed", (bot::speed() + 1) % 3);
        updateTexts();
    }

    void onPrecision(CCObject*) {
        Mod::get()->setSavedValue<int>("precision", (bot::precision() + 1) % 3);
        updateTexts();
    }

    void onDelete(CCObject*) {
        geode::createQuickPopup("Apagar rotas", "Apagar todas as rotas salvas?", "Nao", "Sim",
            [](auto, bool yes) {
                if (!yes) return;
                std::error_code error;
                std::vector<std::filesystem::path> files;
                for (auto& entry : std::filesystem::directory_iterator(Mod::get()->getSaveDir(), error)) {
                    auto name = entry.path().filename().string();
                    if (name.starts_with("rota_")) files.push_back(entry.path());
                }
                for (auto& path : files) std::filesystem::remove(path, error);
                bot::file.clear();
                Notification::create("Rotas apagadas")->show();
            });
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
        BotPopup::create()->show();
    }
};
