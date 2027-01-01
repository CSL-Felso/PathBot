#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace geode::prelude;

// Busca em profundidade com retrocesso: decide SEGURAR ou SOLTAR a cada passo.
// Sem macro e sem aprender com mortes. O jogador sempre segue a rota mais longa ja testada.
// A rota e calculada ANTES de o level comecar (ate WARM_MAX_S segundos).
// Limites: dual, teleporte, orbs spider/custom e o FUTURO de objetos moveis nao sao previstos.

// Campos de fisica salvos/restaurados. Campo que nao existir no seu SDK e ignorado.
#define BOT_FIELDS(X) \
    X(double, yv, m_yVelocity) X(double, gravity, m_gravity) X(double, yStart, m_yStart) \
    X(double, speedMul, m_speedMultiplier) X(double, accel, m_accelerationOrSpeed) \
    X(double, fall, m_fallSpeed) X(double, total, m_totalTime) X(double, lastJump, m_lastJumpTime) \
    X(double, landTime, m_lastLandTime) \
    X(float, gravityMod, m_gravityMod) X(float, speed, m_playerSpeed) X(float, size, m_vehicleSize) \
    X(CCPoint, mpos, m_position) X(CCPoint, lastPos, m_lastPosition) \
    X(CCPoint, prevPos, m_lastPlayerPos) X(CCPoint, groundPos, m_lastGroundedPos) \
    X(bool, ship, m_isShip) X(bool, bird, m_isBird) X(bool, ball, m_isBall) X(bool, dart, m_isDart) \
    X(bool, robot, m_isRobot) X(bool, spider, m_isSpider) X(bool, swing, m_isSwing) \
    X(bool, upside, m_isUpsideDown) X(bool, ground, m_isOnGround) X(bool, onSlope, m_isOnSlope) \
    X(bool, ground2, m_isOnGround2) X(bool, ground3, m_isOnGround3) X(bool, ground4, m_isOnGround4) \
    X(bool, touchedRing, m_touchedRing) X(bool, everJumped, m_hasEverJumped) \
    X(bool, buffered, m_jumpBuffered) X(bool, wasBuffered, m_wasJumpBuffered) \
    X(bool, stateBuffered, m_stateJumpBuffered) X(bool, robotJump, m_wasRobotJump) \
    X(bool, boosted, m_maybeIsBoosted) X(bool, falling, m_maybeIsFalling) \
    X(bool, accelerating, m_isAccelerating) X(bool, rising, m_isRising) \
    X(int, hitBottom, m_lastCollisionBottom) X(int, hitTop, m_lastCollisionTop) \
    X(double, topMin, m_collidedTopMinY) X(double, bottomMax, m_collidedBottomMaxY) \
    X(double, snapDist, m_snapDistance) X(double, slopeYv, m_yVelocityBeforeSlope) \
    X(float, slopeVel, m_slopeVelocity) X(int, groundState, m_stateOnGround) \
    X(int, prevBottom, m_prevCollisionBottom) X(int, prevTop, m_prevCollisionTop) \
    X(bool, ringState, m_stateRingJump) X(bool, ringUsed, m_ringJumpedSincePress) \
    X(bool, padTouched, m_touchedPad) X(bool, sliding, m_isSliding) X(bool, wasSlope, m_wasOnSlope) \
    X(GameObject*, snapped, m_objectSnappedTo) X(GameObject*, groundObj, m_lastGroundObject) \
    X(GameObject*, preGroundObj, m_preLastGroundObject) X(GameObject*, slopeObj, m_currentSlope) \
    X(GameObject*, collided, m_collidedObject)

namespace bot {
    struct State {
#define DECL(T, n, m) T n{};
        BOT_FIELDS(DECL)
#undef DECL
        CCPoint pos;
        float floorY = 90.f, ceilY = 390.f, dashSlope = 0.f;
        float dx = 1.3f; // quanto o jogador anda em X por passo
        std::array<GameObject*, 8> used{}; // orbs/pads/portais ja ativados
        int usedCount = 0;
        // armed: clique ainda ativa orb; onEdge: apoiado so na quina
        bool held = false, armed = false, dashing = false, onEdge = false;
    };
    struct Node { State s; int tried = 0; bool input = false; bool first = false; };
    enum class Kind { Solid, Hazard, Slope, Orb, Dash, Auto };
    struct Obj {
        GameObject* o;
        Kind kind;
        float x = 0.f, y = 0.f, hw = 0.f, hh = 0.f, radius = 0.f, rot = 0.f;
        CCPoint at{};        // posicao quando foi medido
        int lo = 0, hi = -1; // faixas de X onde esta registrado
    };
    using Clock = std::chrono::steady_clock;

    constexpr float CELL = 60.f;
    constexpr int MAX_CELL = 40000;
    // CUBO: quantos passos ANTES do obstaculo ele TENTA pular primeiro (240 passos = 1 s)
    constexpr float LEAD_TICKS = 12.f;
    // Folga extra contra espinhos (todos os modos menos wave)
    constexpr float EXTRA_MARGIN = 2.5f;
    // Folga MINIMA contra espinhos, mesmo nos trechos apertados (menos wave)
    constexpr float MIN_SPIKE_GAP = 2.f;
    // Folga no ultimo nivel de precisao (passagens de extreme demon)
    constexpr float TIGHT_GAP = .1f;
    // WAVE: folga extra das paredes (aumente se ainda passar perto)
    constexpr float WAVE_MARGIN = 3.f;
    // WAVE: quanto pode se afastar do meio antes de trocar o botao
    constexpr float WAVE_BAND = 2.f;
    // Olheiro: quantos passos ele anda na frente (1920 = 8 s, 4800 = 20 s)
    constexpr int SCOUT_MIN = 1920, SCOUT_MAX = 4800;
    // Pre-calculo: tempo maximo, tempo maximo sem avancar e ms por quadro
    constexpr double WARM_MAX_S = 900.0, WARM_STALL_S = 180.0, WARM_FRAME_MS = 40.0;
    // Quando o jogo sai da rota: ms para recalcular (melhor um engasgo que morrer)
    constexpr double RESCUE_MS = 18.0;
    constexpr int WHOLE_LEVEL = 1000000;
    // Tentativas sem avancar antes de aceitar menos folga
    constexpr int STALL = 30000, STALL_WAVE = 12000;

    PlayerObject* fake = nullptr;
    CCDrawNode* line = nullptr;
    CCLabelBMFont* info = nullptr;
    Ref<OBB2D> playerBox;                // hitbox do cubo para testar objetos girados
    std::deque<Obj> objs;                // enderecos estaveis
    std::vector<std::vector<Obj*>> cells; // objetos separados por faixa de X
    std::vector<Obj*> movers;            // tem grupo: um trigger pode mover
    std::string unsupported;             // o que o level tem e o bot nao simula
    float endX = 0.f;                    // ultimo objeto do level

    std::deque<Node> path;  // busca em andamento. path[0] = passo atual
    std::deque<Node> plan;  // rota mais longa ja testada: e ela que o jogador segue
    size_t same = 0;        // quantos nos do comeco de plan sao iguais aos de path
    std::unordered_set<uint64_t> deadStates;
    std::deque<bool> hint;       // rota anterior, testada primeiro depois de uma correcao
    std::deque<CCPoint> deaths;  // onde o olheiro morreu (desenho)
    State last;

    bool enabled = false, showRoute = true, injecting = false, held = false;
    bool fakeHeld = false, fakeDead = false, ranBot = false, fresh = true;
    bool warmed = false, exhausted = false;
    int lookahead = SCOUT_MIN, tick = 0, tier = 0, tierTick = 0, stall = 0, farTick = 0;
    int replans = 0, jumps = 0;
    size_t warmBest = 0;
    Clock::time_point warmStart, warmProgress;
    double budget = 4.0, safety = 1.5, frameMs = 0;
    float dt = 0.25f, accum = 0.f;
    float deathAt = -1.f, deathRoute = -1.f; // ultima morte (em %)

    void loadSettings() {
        auto m = Mod::get();
        enabled = m->getSettingValue<bool>("enabled");
        lookahead = m->getSettingValue<int64_t>("lookahead");
        budget = m->getSettingValue<double>("budget");
        safety = m->getSettingValue<double>("safety");
        showRoute = m->getSettingValue<bool>("draw-route");
        lookahead = std::clamp(lookahead, SCOUT_MIN, SCOUT_MAX);
        if (budget <= 0) budget = 3.0;
        budget = std::min(budget, 4.0); // mais que isso trava o celular
    }

    bool active() {
        auto pl = PlayLayer::get();
        return enabled && pl && !pl->m_isPracticeMode && !pl->m_isPlatformer;
    }

    // Niveis de precisao: sobe sozinho quando o trecho e apertado
    float margin() { // nunca negativa: encolher o espinho faz o bot morrer
        float base = tier == 0 ? float(safety) : tier == 1 ? float(safety) * .5f : tier == 2 ? .25f : 0.f;
        if (fake->m_isDart) { // wave: longe das paredes quando da
            float size = fake->m_vehicleSize > 0 ? fake->m_vehicleSize : 1.f;
            if (tier == 0) return base + WAVE_MARGIN * size;
            if (tier == 1) return base + WAVE_MARGIN * size * .4f;
            return base;
        }
        if (tier >= 2) return std::max(base, .5f); // os outros nunca encostam
        return base + (tier == 0 ? EXTRA_MARGIN : 1.f);
    }

    bool isFlying(State const& s) { return s.ship || s.bird || s.dart || s.swing; }
    // cubo, bola e aranha: so o instante do clique importa
    bool clickMode(State const& s) { return !isFlying(s) && !s.robot; }
    // nave, UFO e swing mudam de direcao devagar
    bool smooth(State const& s) { return s.ship || s.bird || s.swing; }
    // passos entre decisoes
    int grid(State const& s) {
        if (smooth(s)) return tier == 0 ? 8 : tier == 1 ? 4 : tier == 2 ? 2 : 1;
        if (s.robot) return tier == 0 ? 2 : 1;
        return 1; // wave decide em TODO passo (240 por segundo)
    }

    bool isOrb(GameObjectType t) {
        return t == GameObjectType::YellowJumpRing || t == GameObjectType::PinkJumpRing ||
            t == GameObjectType::RedJumpRing || t == GameObjectType::GravityRing ||
            t == GameObjectType::GreenRing || t == GameObjectType::DropRing;
    }

    bool isAuto(GameObject* o) {
        int id = o->m_objectID;
        if (id == 200 || id == 201 || id == 202 || id == 203 || id == 1334) return true;
        switch (o->m_objectType) {
            case GameObjectType::YellowJumpPad: case GameObjectType::PinkJumpPad:
            case GameObjectType::RedJumpPad: case GameObjectType::GravityPad:
            case GameObjectType::InverseGravityPortal: case GameObjectType::NormalGravityPortal:
            case GameObjectType::CubePortal: case GameObjectType::ShipPortal:
            case GameObjectType::BallPortal: case GameObjectType::UfoPortal:
            case GameObjectType::WavePortal: case GameObjectType::RobotPortal:
            case GameObjectType::SpiderPortal: case GameObjectType::SwingPortal:
            case GameObjectType::MiniSizePortal: case GameObjectType::RegularSizePortal:
                return true;
            default: return false;
        }
    }

    template <class P> void save(P* p, State& s) {
#define SAVE(T, n, m) if constexpr (requires { s.n = p->m; }) s.n = p->m;
        BOT_FIELDS(SAVE)
#undef SAVE
        s.pos = p->getPosition();
    }

    template <class P> void load(P* p, State const& s) {
#define LOAD(T, n, m) if constexpr (requires { p->m = s.n; }) p->m = s.n;
        BOT_FIELDS(LOAD)
#undef LOAD
        if (p->getScaleX() != s.size) p->setScale(s.size);
        p->setPosition(s.pos);
        p->m_isDead = false;
    }

    template <class P> void setSpeed(P* p, float v) {
        if constexpr (requires { p->updateTimeMod(v, true); }) p->updateTimeMod(v, true);
        else p->m_playerSpeed = v;
    }

    void button(bool down) {
        if (down == fakeHeld) return;
        if (down) fake->pushButton(PlayerButton::Jump);
        else fake->releaseButton(PlayerButton::Jump);
        fakeHeld = down;
    }

    float half() { // hitbox: a wave e bem menor
        float size = fake->m_vehicleSize > 0 ? fake->m_vehicleSize : 1.f;
        return (fake->m_isDart ? 5.f : 15.f) * size;
    }

    void setBounds(State& s, float y, bool ball, bool spider) {
        float h = ball ? 240.f : spider ? 270.f : 300.f;
        s.floorY = std::max(90.f, std::floor((y - h / 2) / 30.f) * 30.f);
        s.ceilY = s.floorY + h;
    }

    void useOrb(GameObjectType t) {
        double up = fake->m_isUpsideDown ? -1.0 : 1.0;
        double v = 11.18;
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

    int modeCode() {
        return fake->m_isShip | fake->m_isBird << 1 | fake->m_isBall << 2 | fake->m_isDart << 3 |
            fake->m_isRobot << 4 | fake->m_isSpider << 5 | fake->m_isSwing << 6;
    }

    void useAuto(GameObject* o, State& s) {
        int id = o->m_objectID;
        float sp = id == 200 ? .7f : id == 201 ? .9f : id == 202 ? 1.1f : id == 203 ? 1.3f : id == 1334 ? 1.6f : 0.f;
        if (sp > 0) return setSpeed(fake, sp);

        auto t = o->m_objectType;
        double up = fake->m_isUpsideDown ? -1.0 : 1.0;
        double size = fake->m_vehicleSize < 1.f ? 0.8 : 1.0;
        auto gravityTo = [](bool flipped) {
            if (bool(fake->m_isUpsideDown) == flipped) return;
            fake->m_isUpsideDown = flipped;
            fake->m_yVelocity *= 0.5;
        };
        // na ball o pad impulsiona so 60% (sem isso o bot acha que vai bater no teto)
        double pad = fake->m_isBall ? size * 0.6 : size;
        if (t == GameObjectType::YellowJumpPad || t == GameObjectType::PinkJumpPad ||
            t == GameObjectType::RedJumpPad) fake->m_isOnGround = false;
        switch (t) {
            case GameObjectType::YellowJumpPad: fake->m_yVelocity = up * 16.0 * pad; break;
            case GameObjectType::PinkJumpPad: fake->m_yVelocity = up * 10.4 * pad; break;
            case GameObjectType::RedJumpPad: fake->m_yVelocity = up * 20.0 * pad; break;
            case GameObjectType::GravityPad:
                fake->m_isUpsideDown = !fake->m_isUpsideDown;
                fake->m_yVelocity = up * 9.0 * size;
                break;
            case GameObjectType::InverseGravityPortal: gravityTo(true); break;
            case GameObjectType::NormalGravityPortal: gravityTo(false); break;
            case GameObjectType::MiniSizePortal: fake->m_vehicleSize = 0.6f; fake->setScale(0.6f); break;
            case GameObjectType::RegularSizePortal: fake->m_vehicleSize = 1.f; fake->setScale(1.f); break;
            default: {
                int before = modeCode();
                fake->m_isShip = t == GameObjectType::ShipPortal;
                fake->m_isBall = t == GameObjectType::BallPortal;
                fake->m_isBird = t == GameObjectType::UfoPortal;
                fake->m_isDart = t == GameObjectType::WavePortal;
                fake->m_isRobot = t == GameObjectType::RobotPortal;
                fake->m_isSpider = t == GameObjectType::SpiderPortal;
                fake->m_isSwing = t == GameObjectType::SwingPortal;
                if (before != modeCode()) fake->m_yVelocity *= 0.5;
                setBounds(s, o->getPositionY(), fake->m_isBall, fake->m_isSpider);
            }
        }
    }

    // false = a rampa mata. Fora da wave o jogador desliza por cima (aproximado)
    bool slope(GameObject* o, CCRect const& r) {
        int turns = ((int(std::lround(o->getRotation() / 90.f)) % 4) + 4) % 4;
        float sx = o->isFlipX() ? -1.f : 1.f, sy = o->isFlipY() ? 1.f : -1.f;
        for (int i = 0; i < turns; i++) { float t = sx; sx = sy; sy = -t; }
        auto pos = fake->getPosition();
        float h = half(), g = fake->m_isDart ? h + margin() : h;
        if (r.size.width <= 0 || !CCRect(pos.x - g, pos.y - g, g * 2, g * 2).intersectsRect(r)) return true;
        float px = sx > 0 ? std::min(pos.x + g, r.getMaxX()) : std::max(pos.x - g, r.getMinX());
        float surface = r.getMidY() - sx * sy * r.size.height * ((px - r.getMidX()) / r.size.width);
        bool floor = sy < 0;
        if (floor ? pos.y - g >= surface : pos.y + g <= surface) return true;
        if (fake->m_isDart) return false;
        float target = floor ? surface + h : surface - h;
        if (std::abs(target - pos.y) > h * 1.2f) return false; // bateu de lado
        pos.y = target;
        fake->setPosition(pos);
        if (floor ? fake->m_yVelocity < 0 : fake->m_yVelocity > 0) fake->m_yVelocity = 0;
        if (floor != bool(fake->m_isUpsideDown)) fake->m_isOnGround = true;
        return true;
    }

    // Gravidade invertida: existe onde pousar (ou pad/orb/portal) acima?
    bool landingAbove(CCPoint pos) {
        int first = std::max(0, int((pos.x - 30.f) / CELL));
        int lastCell = std::min(int((pos.x + 360.f) / CELL), int(cells.size()) - 1);
        for (int c = first; c <= lastCell; c++) {
            for (Obj const* p : cells[c]) {
                Obj const& ob = *p;
                if (ob.kind == Kind::Hazard || ob.o->m_isGroupDisabled) continue;
                float above = ob.y - pos.y;
                if (above > -15.f && above < 420.f && ob.x + ob.hw > pos.x - 30.f) return true;
            }
        }
        return false;
    }

    // Objeto girado: usa a hitbox girada do jogo, nao o quadrado em volta dela
    bool hitsHazard(Obj const& ob, CCPoint pos, float reach, CCRect const& r) {
        CCRect safe(pos.x - reach, pos.y - reach, reach * 2, reach * 2);
        if (ob.radius > 0) { // serras sao circulos
            CCPoint center = ob.o->getPosition();
            float px = std::clamp(center.x, safe.getMinX(), safe.getMaxX());
            float py = std::clamp(center.y, safe.getMinY(), safe.getMaxY());
            return ccpDistance(center, ccp(px, py)) <= ob.radius;
        }
        if (ob.o->m_shouldUseOuterOb && playerBox) {
            if (OBB2D* box = ob.o->getOrientedBox()) {
                if (!safe.intersectsRect(box->getBoundingRect())) return false;
                playerBox->calculateWithCenter(pos, reach * 2, reach * 2, 0.f);
                return box->overlaps1Way(playerBox) && playerBox->overlaps1Way(box);
            }
        }
        return safe.intersectsRect(r);
    }

    // Simula UM passo a partir de um estado salvo. false = morreu
    bool advance(State const& from, bool in, State& to) {
        button(from.held);
        load(fake, from);
        fakeDead = false;
        to = from;
        if (in != from.held) { button(in); to.armed = in; }
        fake->update(dt);
        // o clique que virou pulo no chao ja foi gasto: segurando, ele nao ativa orb
        if (in && from.ground && !isFlying(from) && std::abs(fake->m_yVelocity - from.yv) > 2.0) {
            if (from.onEdge && tier < 2) return false; // nao depende da quina
            to.armed = false;
        }
        fake->m_isOnGround = false;

        CCPoint pos = fake->getPosition();
        if (pos.x > from.pos.x) to.dx = pos.x - from.pos.x;
        if (to.dashing) {
            if (!in) to.dashing = false;
            else {
                pos.y = from.pos.y + (pos.x - from.pos.x) * to.dashSlope;
                fake->setPosition(pos);
                fake->m_yVelocity = 0;
            }
        }
        float h = half();
        bool bounded = fake->m_isShip || fake->m_isBird || fake->m_isBall ||
            fake->m_isDart || fake->m_isSpider || fake->m_isSwing;
        float floorY = bounded ? to.floorY : 90.f;
        if (pos.y - h <= floorY) {
            pos.y = floorY + h;
            fake->setPosition(pos);
            if (fake->m_yVelocity < 0) fake->m_yVelocity = 0;
            if (!fake->m_isUpsideDown) fake->m_isOnGround = true;
        }
        if (bounded && pos.y + h >= to.ceilY) {
            pos.y = to.ceilY - h;
            fake->setPosition(pos);
            if (fake->m_yVelocity > 0) fake->m_yVelocity = 0;
            if (fake->m_isUpsideDown) fake->m_isOnGround = true;
        }
        if (pos.y > 2790.f) return false;
        // evita se jogar pro ceu com gravity orb/pad/portal
        if (!bounded && fake->m_isUpsideDown && !fake->m_isOnGround && fake->m_yVelocity > 0 &&
            pos.y > 150.f && !landingAbove(pos)) {
            return false;
        }

        float m = margin();
        // Quanto do cubo precisa estar em cima do bloco para contar como apoio firme
        float edge = tier == 0 ? 8.f : tier == 1 ? 5.f : tier == 2 ? 2.f : 0.f;
        bool support = pos.y - half() <= floorY + .5f, sliver = false;
        // uma celula basta (tem tudo a ate 60 de distancia), com blocos e rampas primeiro
        int c = int(pos.x / CELL);
        if (c >= 0 && c < int(cells.size())) {
            for (Obj const* p : cells[c]) {
                Obj const& ob = *p;
                pos = fake->getPosition();
                // descarte rapido antes de pedir o retangulo ao jogo
                if (std::abs(ob.x - pos.x) > ob.hw + 40.f || std::abs(ob.y - pos.y) > ob.hh + 60.f) continue;
                if (ob.o->m_isGroupDisabled) continue;
                h = half();
                CCRect me(pos.x - h, pos.y - h, h * 2, h * 2);
                CCRect wide(pos.x - h - m, pos.y - h - m, (h + m) * 2, (h + m) * 2);
                CCRect r = ob.o->getObjectRect();

                switch (ob.kind) {
                    case Kind::Hazard: {
                        // so no ultimo nivel a folga cai, para passagens muito apertadas
                        float gap = fake->m_isDart ? m : tier < 3 ? std::max(m, MIN_SPIKE_GAP) : TIGHT_GAP;
                        if (hitsHazard(ob, pos, h + gap, r)) return false;
                        break;
                    }
                    case Kind::Orb: case Kind::Dash: case Kind::Auto: {
                        if (!me.intersectsRect(r)) break;
                        if (std::find(to.used.begin(), to.used.end(), ob.o) != to.used.end()) break;
                        if (ob.kind != Kind::Auto) {
                            if (!to.armed) break;
                            to.armed = false;
                        }
                        if (ob.kind == Kind::Orb) useOrb(ob.o->m_objectType);
                        else if (ob.kind == Kind::Auto) useAuto(ob.o, to);
                        else {
                            float angle = std::remainder(-ob.o->getRotation(), 360.f);
                            to.dashing = true;
                            to.dashSlope = std::tan(std::clamp(angle, -70.f, 70.f) * 0.0174533f);
                            if (ob.o->m_objectType == GameObjectType::GravityDashRing)
                                fake->m_isUpsideDown = !fake->m_isUpsideDown;
                            fake->m_yVelocity = 0;
                        }
                        to.used[to.usedCount++ % to.used.size()] = ob.o;
                        break;
                    }
                    case Kind::Slope:
                        if (!slope(ob.o, r)) return false;
                        if (fake->m_isOnGround) support = true;
                        break;
                    case Kind::Solid: {
                        if (fake->m_isDart) {
                            if (wide.intersectsRect(r)) return false;
                            break;
                        }
                        if (!me.intersectsRect(r)) break;
                        // o proprio jogo decide: sobe no bloco, bate a cabeca ou morre.
                        // Encostar a caixa de fora na lateral NAO mata.
                        fake->collidedWithObject(dt, ob.o, r, false);
                        if (fakeDead) return false;
                        CCPoint at = fake->getPosition();
                        // caixa de dentro (a que mata), com uma folguinha no nivel 0
                        float core = 4.5f * fake->m_vehicleSize + (tier == 0 ? .5f : 0.f);
                        if (CCRect(at.x - core, at.y - core, core * 2, core * 2).intersectsRect(r)) return false;
                        // apoiado neste bloco: firme ou so na quina de tras?
                        float feet = fake->m_isUpsideDown ? at.y + h - r.getMinY() : at.y - h - r.getMaxY();
                        if (std::abs(feet) < 1.5f) {
                            if (r.getMaxX() - (at.x - h) >= edge) support = true;
                            else sliver = true;
                        }
                        break;
                    }
                }
            }
        }
        save(fake, to);
        to.held = in;
        if (!in) to.armed = false;
        to.onEdge = sliver && !support;
        return true;
    }

    // Estados que ja se provaram sem saida nao sao testados de novo
    uint64_t key(State const& s, int t) {
        // voo suave: agrupa estados quase iguais, senao a busca nunca termina
        double qy = smooth(s) ? (tier < 2 ? .25 : 1.0) : (tier < 2 ? 2.0 : 10.0);
        double qv = smooth(s) ? (tier < 2 ? 2.0 : 10.0) : qy * 5;
        uint64_t h = 1469598103934665603ULL;
        auto mix = [&](long long v) { h = (h ^ static_cast<uint64_t>(v)) * 1099511628211ULL; };
        mix(t);
        mix(std::llround(s.pos.x * 2));
        mix(std::llround(s.pos.y * qy));
        mix(std::llround(s.yv * qv));
        mix(s.held | s.armed << 1 | s.upside << 2 | s.ground << 3 | s.ship << 4 | s.bird << 5 |
            s.ball << 6 | s.dart << 7 | s.robot << 8 | s.spider << 9 | s.swing << 10 |
            s.dashing << 11 | s.buffered << 12 | s.boosted << 13 | s.accelerating << 14 |
            s.onEdge << 15);
        mix(std::llround(s.size * 10));
        mix(std::llround(s.speed * 10));
        mix(std::llround(s.floorY));
        mix(s.usedCount);
        if (s.robot) mix(std::llround(s.accel * 100)); // tempo de pulo do robo
        return h;
    }

    // true = ha espinho ou bloco logo a frente, na altura do cubo
    bool obstacleAhead(State const& s) {
        float h = 15.f * (s.size > 0 ? s.size : 1.f);
        float front = s.pos.x + h;
        float lead = s.dx * LEAD_TICKS; // acompanha a velocidade do nivel
        int first = std::max(0, int(front / CELL));
        int lastCell = std::min(int((front + lead) / CELL), int(cells.size()) - 1);
        for (int c = first; c <= lastCell; c++) {
            for (Obj const* p : cells[c]) {
                Obj const& ob = *p;
                if (ob.kind != Kind::Hazard && ob.kind != Kind::Solid) continue;
                if (ob.o->m_isGroupDisabled) continue;
                float gap = ob.x - ob.hw - front;
                if (gap < 0.f || gap > lead) continue;
                if (std::abs(ob.y - s.pos.y) < ob.hh + h - 2.f) return true; // -2 ignora o chao
            }
        }
        return false;
    }

    // true = tem "teto" baixo (corredor): o cubo deve preferir SEGURAR
    bool corridor(State const& s) {
        float h = 15.f * (s.size > 0 ? s.size : 1.f);
        float up = s.upside ? -1.f : 1.f;
        int first = std::max(0, int((s.pos.x - h) / CELL));
        int lastCell = std::min(int((s.pos.x + 90.f) / CELL), int(cells.size()) - 1);
        for (int c = first; c <= lastCell; c++) {
            for (Obj const* p : cells[c]) {
                Obj const& ob = *p;
                if (ob.kind != Kind::Hazard && ob.kind != Kind::Solid) continue;
                if (ob.o->m_isGroupDisabled) continue;
                if (ob.x + ob.hw < s.pos.x - h || ob.x - ob.hw > s.pos.x + 90.f) continue;
                float above = (ob.y - s.pos.y) * up - ob.hh - h; // vao acima da cabeca
                if (above > 0.f && above < 75.f) return true;
            }
        }
        return false;
    }

    // true = tem pad logo a frente: primeiro testa passar por ele sem clicar
    bool padAhead(State const& s) {
        float h = 15.f * (s.size > 0 ? s.size : 1.f);
        float front = s.pos.x + h;
        float reach = s.dx * LEAD_TICKS + 30.f;
        int first = std::max(0, int((s.pos.x - h) / CELL));
        int lastCell = std::min(int((front + reach) / CELL), int(cells.size()) - 1);
        for (int c = first; c <= lastCell; c++) {
            for (Obj const* p : cells[c]) {
                Obj const& ob = *p;
                if (ob.kind != Kind::Auto || ob.o->m_isGroupDisabled) continue;
                auto t = ob.o->m_objectType;
                if (t != GameObjectType::YellowJumpPad && t != GameObjectType::PinkJumpPad &&
                    t != GameObjectType::RedJumpPad && t != GameObjectType::GravityPad) continue;
                if (std::find(s.used.begin(), s.used.end(), ob.o) != s.used.end()) continue;
                if (ob.x + ob.hw < s.pos.x - h || ob.x - ob.hw > front + reach) continue;
                if (std::abs(ob.y - s.pos.y) < ob.hh + h + 2.f) return true;
            }
        }
        return false;
    }

    // Centro do vao livre logo a frente (wave, nave, UFO e swing voam pelo meio)
    float gapCenter(State const& s) {
        static std::vector<std::pair<float, float>> blocked;
        float h = (s.dart ? 5.f : 15.f) * (s.size > 0 ? s.size : 1.f);
        // olha longe primeiro; se o corredor inclina demais, olha mais perto
        std::array<float, 3> aheads{120.f, 75.f, 30.f};
        if (s.dart) aheads = {45.f, 25.f, 10.f};
        for (float ahead : aheads) {
            blocked.clear();
            float left = s.pos.x - h, right = s.pos.x + ahead;
            int first = std::max(0, int(left / CELL));
            int lastCell = std::min(int(right / CELL), int(cells.size()) - 1);
            for (int c = first; c <= lastCell; c++) {
                for (Obj const* p : cells[c]) {
                    Obj const& ob = *p;
                    if (ob.kind != Kind::Hazard && ob.kind != Kind::Solid && ob.kind != Kind::Slope) continue;
                    if (ob.o->m_isGroupDisabled) continue;
                    if (ob.x + ob.hw < left || ob.x - ob.hw > right) continue;
                    blocked.emplace_back(ob.y - ob.hh, ob.y + ob.hh);
                }
            }
            std::sort(blocked.begin(), blocked.end());
            float low = s.floorY, center = 0.f, bestDist = 1e9f;
            auto consider = [&](float top) {
                if (top - low < h * 2.f) return; // nao cabe
                float dist = s.pos.y < low ? low - s.pos.y : s.pos.y > top ? s.pos.y - top : 0.f;
                if (dist < bestDist) { bestDist = dist; center = (low + top) / 2.f; }
            };
            for (auto const& [bottom, top] : blocked) {
                consider(std::min(bottom, s.ceilY));
                low = std::max(low, top);
            }
            consider(s.ceilY);
            if (bestDist < 1e9f) return center;
        }
        return s.pos.y;
    }

    bool orbNear(State const& s) {
        int c = int(s.pos.x / CELL);
        if (c < 0 || c >= int(cells.size())) return false;
        for (Obj const* p : cells[c]) {
            Obj const& ob = *p;
            if (ob.kind != Kind::Orb && ob.kind != Kind::Dash) continue;
            if (std::abs(ob.x - s.pos.x) < ob.hw + 55.f && std::abs(ob.y - s.pos.y) < ob.hh + 75.f) return true;
        }
        return false;
    }

    // Quantas opcoes testar neste passo. forced = botao quando so ha uma
    int choices(State const& s, int t, bool& forced) {
        if (clickMode(s)) {
            // no chao decide em TODO passo (frame perfect)
            bool airborne = !s.ground && !s.dashing && std::abs(s.yv) > 1.0;
            // CUBO no ar: mantem o botao como esta. Segurar o clique do pulo passa
            // pela orb sem ativar (soltar sozinho estragava esse hold)
            forced = !s.ball && !s.spider && s.held;
            return airborne && !orbNear(s) ? 1 : 2;
        }
        forced = s.held;
        return t % grid(s) == 0 ? 2 : 1;
    }

    // Qual botao testar PRIMEIRO (o outro so e testado se este morrer)
    bool preference(State const& s) {
        if (s.dart) { // wave: mira no meio do vao
            float diff = gapCenter(s) - s.pos.y;
            if (s.upside) diff = -diff;
            if (diff > WAVE_BAND) return true;
            if (diff < -WAVE_BAND) return false;
            return s.held;
        }
        if (s.ship || s.bird || s.swing) {
            float predicted = s.pos.y + float(s.yv) * 4.f;
            float target = gapCenter(s);
            bool push = s.upside ? predicted > target : predicted < target;
            if (s.ship) return push;
            return push && !s.held; // UFO e swing agem no clique
        }
        if (s.ground && !s.dashing) {
            // solta e simula o voo do pad; se morrer, o retrocesso testa o clique
            if (padAhead(s)) return false;
            bool jump = obstacleAhead(s);
            if (s.ball || s.spider) return jump && !s.held; // precisa de clique novo
            if (!s.robot && s.held && corridor(s)) return true;
            return jump;
        }
        // ROBO no ar: continua segurando (pulo alto); o retrocesso testa soltar antes
        if (s.robot) return s.held;
        // CUBO em corredor: mantem o botao apertado (hold)
        if (!s.ball && !s.spider && s.held && corridor(s)) return true;
        return false;
    }

    // Guarda a rota mais longa ja encontrada (copia so o que mudou)
    void remember() {
        if (path.size() <= plan.size()) return;
        plan.erase(plan.begin() + same, plan.end());
        plan.insert(plan.end(), path.begin() + same, path.end());
        same = path.size();
    }

    // A busca volta a partir da rota escolhida
    void resume() {
        path = plan;
        for (auto& node : path) { node.tried = 1; node.first = node.input; }
        if (!path.empty()) path.back().tried = 0;
        same = path.size();
    }

    bool done() { return endX > 0.f && !plan.empty() && plan.back().s.pos.x > endX + 300.f; }

    // O OLHEIRO: anda na frente do jogador; continua no proximo passo
    void search(double fixedLimit = 0, int horizon = 0) {
        auto start = Clock::now();
        auto spent = [&] { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
        // poupa FPS: quanto mais adiantado o olheiro, menos tempo ele gasta
        double limit = fixedLimit > 0 ? fixedLimit
            : plan.size() < 240 ? budget * 2 : plan.size() < 960 ? budget : budget * .35;
        if (horizon <= 0) horizon = lookahead;

        for (int it = 0; !path.empty() && int(path.size()) <= horizon && !done(); it++) {
            if (it >= 2 && frameMs + spent() > limit) break;
            // preso na precisao maxima: o erro esta mais atras. Volta 0.5 s, 1 s, 2 s... ate 16 s
            if (tier == 3 && stall > STALL && path.size() > 1) {
                size_t back = size_t(120) << std::min(jumps, 5);
                jumps++;
                path.resize(path.size() > back ? path.size() - back : 1);
                same = std::min(same, path.size());
                stall = 0;
                continue;
            }
            bool wave = path.back().s.dart;
            Node& n = path.back();
            int t = tick + int(path.size()) - 1;
            bool forced = false;
            int options = choices(n.s, t, forced);
            bool stuck = tier < 3 && stall > (wave ? STALL_WAVE : STALL);

            if (n.tried >= options || stuck) {
                if (path.size() > 1 && !stuck) { // volta um passo
                    deadStates.insert(key(n.s, t));
                    path.pop_back();
                    same = std::min(same, path.size());
                    continue;
                }
                if (tier == 3) { exhausted = true; break; }
                tier++; // mais precisao e menos folga
                tierTick = farTick;
                // refaz so o trecho perto do problema; o comeco continua
                path.resize(path.size() > 720 ? path.size() - 720 : 1);
                same = std::min(same, path.size());
                for (auto& node : path) { node.tried = 1; node.first = node.input; }
                path.back().tried = 0;
                deadStates.clear();
                stall = 0;
                continue;
            }
            if (n.tried == 0) {
                size_t i = path.size() - 1;
                if (options == 1) n.first = forced;
                else if (i < hint.size()) n.first = hint[i];
                else n.first = preference(n.s);
            }
            bool in = n.tried++ == 0 ? n.first : !n.first;
            if (n.input != in) {
                n.input = in;
                same = std::min(same, path.size() - 1);
            }
            stall++;
            State next;
            if (!advance(n.s, in, next)) {
                deaths.push_back(fake->getPosition());
                if (deaths.size() > 40) deaths.pop_front();
                continue;
            }
            if (deadStates.count(key(next, t + 1))) continue;
            path.push_back({next});
            remember();
            if (t + 1 > farTick) {
                farTick = t + 1;
                stall = 0;
                jumps = 0;
                if (tier > 0 && farTick > tierTick + 240) { // passou do aperto
                    tier = 0;
                    deadStates.clear();
                }
            }
        }
        if (deadStates.size() > 600000) deadStates.clear();
        frameMs += spent();
    }

    // Confere a rota ate perto do fim (pega objetos que se moveram ou sumiram)
    void validate() {
        State tmp;
        int keep = tier;
        tier = 3; // so descarta se for morte de verdade
        for (size_t i = 0; i + 1 < plan.size() && i < 120; i++) {
            if (advance(plan[i].s, plan[i].input, tmp)) continue;
            plan.resize(i + 1);
            resume();
            deadStates.clear();
            farTick = tick + int(i);
            stall = 0;
            break;
        }
        tier = keep;
    }

    // Modo, gravidade ou tamanho diferentes do previsto
    bool formChanged(PlayerObject* r, State const& s) {
        return r->m_isShip != s.ship || r->m_isBird != s.bird || r->m_isBall != s.ball ||
            r->m_isDart != s.dart || r->m_isRobot != s.robot || r->m_isSpider != s.spider ||
            r->m_isSwing != s.swing || r->m_isUpsideDown != s.upside ||
            std::abs(r->m_vehicleSize - s.size) > 0.01f;
    }

    bool diverged(PlayerObject* r, State const& s) {
        CCPoint p = r->getPosition();
        return std::abs(p.y - s.pos.y) > 1.f || std::abs(p.x - s.pos.x) > 4.f ||
            std::abs(r->m_yVelocity - s.yv) > 1.0 || formChanged(r, s);
    }

    // Recomeca a busca a partir do jogador real
    void replan(PlayerObject* real) {
        for (size_t i = 0; i + 1 < plan.size(); i++) {
            if (i < hint.size()) hint[i] = plan[i].input;
            else hint.push_back(plan[i].input);
        }
        if (!fresh) replans++;
        State s = last;
        bool changed = !fresh && formChanged(real, s);
        fake->copyAttributes(real);
        fake->m_holdingButtons = real->m_holdingButtons;
        fakeHeld = held;
        save(real, s);
        s.held = held;
        s.armed = s.armed && held;
        s.dashing = real->m_isDashing;
        s.onEdge = false;
        if (changed) { // a previsao errou um portal: deixa ele ser ativado de novo
            s.used.fill(nullptr);
            s.usedCount = 0;
        }
        if (fresh || changed) setBounds(s, s.pos.y, s.ball, s.spider);
        fresh = false;
        plan.assign(1, Node{s});
        path = plan;
        same = 1;
        deadStates.clear();
        tier = tierTick = 0;
        farTick = tick;
        stall = jumps = 0;
        exhausted = false;
    }

    // O jogador andou um passo: a rota e a busca andam junto
    void advanceRoot() {
        if (!hint.empty()) hint.pop_front();
        if (plan.size() < 2) {
            last = plan.front().s;
            plan.clear();
            path.clear();
            same = 0;
            return;
        }
        bool agrees = path.size() > 1 && path.front().input == plan.front().input;
        plan.pop_front();
        last = plan.front().s;
        if (agrees) {
            path.pop_front();
            if (same > 0) same--;
        } else resume();
    }

    // Mede o objeto onde ele esta AGORA e registra nas faixas de X
    void place(Obj& ob) {
        ob.at = ob.o->getRealPosition();
        ob.rot = ob.o->getRotation();
        CCRect r = ob.o->getObjectRect();
        if (ob.radius <= 0 && ob.o->m_shouldUseOuterOb) {
            if (OBB2D* box = ob.o->getOrientedBox()) r = box->getBoundingRect();
        }
        ob.x = r.getMidX();
        ob.y = r.getMidY();
        ob.hw = std::max(r.size.width / 2, ob.radius);
        ob.hh = std::max(r.size.height / 2, ob.radius);
        int a = std::max(0, int((ob.x - ob.hw - 60.f) / CELL));
        int b = std::max(0, int((ob.x + ob.hw + 60.f) / CELL));
        bool fits = b <= MAX_CELL && b - a <= 400;
        if (fits && a == ob.lo && b == ob.hi) return; // mesmas faixas: nada a reindexar
        for (int i = ob.lo; i <= ob.hi; i++) std::erase(cells[i], &ob);
        ob.hi = ob.lo - 1;
        if (!fits) return;
        if (b >= int(cells.size())) cells.resize(b + 1);
        bool ground = ob.kind == Kind::Solid || ob.kind == Kind::Slope;
        for (int i = a; i <= b; i++) {
            auto& cell = cells[i];
            // blocos e rampas primeiro (eles ajustam a posicao)
            auto spot = !ground ? cell.end() : std::find_if(cell.begin(), cell.end(), [](Obj const* other) {
                return other->kind != Kind::Solid && other->kind != Kind::Slope;
            });
            cell.insert(spot, &ob);
        }
        ob.lo = a;
        ob.hi = b;
    }

    // Objetos movidos por trigger: atualiza onde eles estao
    void refresh() {
        bool moved = false;
        for (Obj* ob : movers) {
            CCPoint now = ob->o->getRealPosition();
            if (std::abs(now.x - ob->at.x) < .5f && std::abs(now.y - ob->at.y) < .5f &&
                std::abs(ob->o->getRotation() - ob->rot) < 1.f) continue;
            place(*ob);
            moved = true;
        }
        if (moved && tick % 64 == 0) deadStates.clear(); // o que era sem saida pode ter aberto
    }

    void press(GJBaseGameLayer* layer, bool down) {
        injecting = true;
        layer->handleButton(down, 1, true);
        injecting = false;
        held = down;
    }

    float percent(float x) { return endX > 0.f ? std::clamp(x / endX * 100.f, 0.f, 100.f) : 0.f; }

    void drawRoute() {
        if (line) line->clear();
        if (!showRoute || plan.empty()) {
            if (info) info->setString("");
            return;
        }
        if (info) {
            auto text = fmt::format("rota ~{:.1f}% | correcoes {}", percent(plan.back().s.pos.x), replans);
            if (deathAt >= 0.f)
                text += fmt::format(" | morreu ~{:.1f}% (rota ~{:.1f}%)", deathAt, deathRoute);
            text += unsupported;
            info->setString(text.c_str());
        }
        if (!line) return;
        // desenha so os proximos 3 s (desenhar tudo derruba o FPS)
        size_t n = std::min(plan.size(), size_t(720));
        for (size_t i = 8; i < n; i += 8) {
            line->drawSegment(plan[i - 8].s.pos, plan[i].s.pos, 0.7f, ccc4f(0.f, 1.f, 0.4f, 0.9f));
        }
        // vermelho: onde o olheiro morreu; azul: ate onde a rota chega
        for (auto const& p : deaths) line->drawDot(p, 2.5f, ccc4f(1.f, 0.1f, 0.1f, 0.8f));
        line->drawDot(plan.back().s.pos, 7.f, ccc4f(0.1f, 0.6f, 1.f, 0.9f));
    }

    void reset() { // nada passa de uma tentativa para a outra (sem macro)
        path.clear();
        plan.clear();
        hint.clear();
        deadStates.clear();
        deaths.clear();
        same = 0;
        last = State{};
        tick = tier = tierTick = stall = farTick = 0;
        replans = jumps = 0;
        warmed = false;
        warmBest = 0;
        dt = 0.25f;
        accum = 0.f;
        held = false;
        fresh = true;
        if (line) line->clear();
    }

    // Antes de comecar: segura o jogo e calcula o level inteiro
    bool warming(PlayerObject* real) {
        if (warmed || tick > 0 || endX <= 0.f) return false;
        if (plan.empty()) {
            refresh(); // o reinicio devolveu os objetos ao lugar
            replan(real);
            warmStart = warmProgress = Clock::now();
        }
        search(WARM_FRAME_MS, WHOLE_LEVEL);
        auto now = Clock::now();
        if (plan.size() > warmBest) {
            warmBest = plan.size();
            warmProgress = now;
        }
        double total = std::chrono::duration<double>(now - warmStart).count();
        double stopped = std::chrono::duration<double>(now - warmProgress).count();
        if (done() || exhausted || total > WARM_MAX_S || stopped > WARM_STALL_S) {
            warmed = true;
            drawRoute();
            return false;
        }
        if (info) {
            auto text = fmt::format("calculando rota: {:.1f}% ({:.0f} s)", percent(plan.back().s.pos.x), total);
            text += unsupported;
            info->setString(text.c_str());
        }
        return true;
    }

    void step(GJBaseGameLayer* layer, PlayerObject* real) {
        ranBot = true;
        if (accum > 0.f && accum < 1.f) dt = accum;
        accum = 0.f;

        if (tick % 8 == 0) refresh();
        bool lost = plan.empty() || diverged(real, plan.front().s);
        if (lost) replan(real);
        if (tick % 32 == 0) validate();
        if (lost && tick > 0) search(RESCUE_MS, 960);
        else search();
        // a busca ja provou que o botao atual da rota leva a morte: usa a outra opcao
        if (path.size() > 1 && path.front().tried > 1 && path.front().input != plan.front().input) {
            plan = path;
            same = plan.size();
        }

        bool in = plan.size() > 1 ? plan.front().input : held;
        if (in != held) press(layer, in);
        if (tick % 16 == 0) drawRoute();
        advanceRoot();
        tick++;
    }

    void addObject(GameObject* o) {
        if (o->m_isNoTouch) return;
        auto t = o->m_objectType;
        Kind kind;
        if (isOrb(t)) kind = Kind::Orb;
        else if (t == GameObjectType::DashRing || t == GameObjectType::GravityDashRing) kind = Kind::Dash;
        else if (isAuto(o)) kind = Kind::Auto;
        else if (o->m_isPassable) return;
        else if (t == GameObjectType::Solid || t == GameObjectType::Breakable) kind = Kind::Solid;
        else if (t == GameObjectType::Hazard || t == GameObjectType::AnimatedHazard) kind = Kind::Hazard;
        else if (t == GameObjectType::Slope) kind = Kind::Slope;
        else return;

        objs.push_back({o, kind});
        Obj& ob = objs.back();
        if (kind == Kind::Hazard && o->m_objectRadius > 0) {
            ob.radius = o->m_objectRadius * std::max(std::abs(o->getScaleX()), std::abs(o->getScaleY()));
        }
        place(ob);
        if (o->m_groupCount > 0) movers.push_back(&ob);
    }

    void clearObjects() {
        cells.clear();
        movers.clear();
        objs.clear();
        unsupported.clear();
        endX = 0.f;
    }

    void build(CCArray* objects) {
        clearObjects();
        bool dual = false, teleport = false, spider = false;
        for (auto obj : CCArrayExt<GameObject*>(objects)) {
            endX = std::max(endX, float(obj->getPositionX()));
            auto t = obj->m_objectType;
            dual |= t == GameObjectType::DualPortal;
            teleport |= t == GameObjectType::TeleportPortal || t == GameObjectType::TeleportOrb;
            spider |= t == GameObjectType::SpiderOrb || t == GameObjectType::SpiderPad;
            addObject(obj);
        }
        if (dual) unsupported += " | SEM SUPORTE: dual";
        if (teleport) unsupported += " | SEM SUPORTE: teleporte";
        if (spider) unsupported += " | SEM SUPORTE: orb/pad spider";
    }

    // Fica na tela e no log: rota perto da morte = a busca nao achou saida;
    // rota bem maior que a morte = o jogo fez diferente da simulacao
    void reportDeath(PlayerObject* p) {
        deathAt = percent(p->getPositionX());
        deathRoute = plan.empty() ? deathAt : percent(plan.back().s.pos.x);
        log::info("bot morreu: x={:.0f} y={:.0f} (~{:.1f}%) rota ate ~{:.1f}% passo={} correcoes={}",
            float(p->getPositionX()), float(p->getPositionY()), deathAt, deathRoute, tick, replans);
        drawRoute();
    }
}

class $modify(PlayerObject) {
    void update(float delta) {
        auto pl = PlayLayer::get();
        if (pl && pl->m_player1 == this) bot::accum += delta;
        PlayerObject::update(delta);
    }

    // os pulos simulados nao entram nas estatisticas
    void incrementJumps() {
        if (static_cast<PlayerObject*>(this) == bot::fake) return;
        PlayerObject::incrementJumps();
    }
};

class $modify(GJBaseGameLayer) {
    void update(float delta) {
        bot::frameMs = 0; // orcamento de tempo e por quadro
        auto pl = PlayLayer::get();
        if (bot::fake && bot::active() && static_cast<GJBaseGameLayer*>(pl) == this &&
            bot::warming(pl->m_player1)) return;
        GJBaseGameLayer::update(delta);
    }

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
        bot::line = nullptr;
        bot::info = nullptr;
        bot::clearObjects();
        bot::ranBot = false;
        bot::deathAt = bot::deathRoute = -1.f;
        bot::loadSettings();
        bot::playerBox = OBB2D::create(ccp(0.f, 0.f), 30.f, 30.f, 0.f);
        if (!PlayLayer::init(level, a, b)) return false;

        bot::fake = PlayerObject::create(1, 1, this, m_objectLayer, false);
        bot::fake->setVisible(false);
        bot::fake->m_playEffects = false;
        m_objectLayer->addChild(bot::fake);
        bot::line = CCDrawNode::create();
        m_objectLayer->addChild(bot::line, 1000);
        bot::info = CCLabelBMFont::create("", "bigFont.fnt");
        bot::info->setScale(0.3f);
        bot::info->setOpacity(180);
        bot::info->setPosition(ccp(CCDirector::sharedDirector()->getWinSize().width / 2.f, 10.f));
        this->addChild(bot::info, 1000);
        return true;
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        bot::build(m_objects);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        bot::loadSettings();
        bot::reset();
        if (bot::active()) bot::press(this, false);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (player == bot::fake) {
            bot::fakeDead = true;
            return;
        }
        // Modo seguro: run do bot nao salva progresso
        bool wasDead = player->m_isDead;
        bool old = m_isTestMode;
        if (bot::ranBot) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
        if (bot::ranBot && !wasDead && player->m_isDead) bot::reportDeath(player);
    }

    void levelComplete() {
        bool old = m_isTestMode;
        if (bot::ranBot) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }

    void onQuit() {
        bot::fake = nullptr;
        bot::line = nullptr;
        bot::info = nullptr;
        bot::playerBox = nullptr;
        bot::clearObjects();
        bot::reset();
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
