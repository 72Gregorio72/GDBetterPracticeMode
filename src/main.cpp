#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/UILayer.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <deque>
#include <optional>

using namespace geode::prelude;

// Trackmania-style respawn: when you die after a purple checkpoint (keybind, default C) the game goes back
// to a hidden snapshot a few seconds before it and replays your own recorded inputs as a ghost.
// When the ghost reaches the checkpoint we load the player's exact state from it, so any tiny
// desync during the ghost is wiped out before you get control.

// Hidden snapshots are taken on a fixed schedule and only the last lead-in window is kept (a rolling
// window, overwritten as you play). ~50 per window: 0.05s apart for 1s, sparser for long lead-ins
// so memory stays bounded on heavy levels.
constexpr double MIN_SNAP_INTERVAL = 0.05;
constexpr double SNAPS_PER_WINDOW = 50;
// every this many ticks the player's position and vertical speed are saved while playing and re-applied
// during the ghost, so tiny per-input timing errors can't pile up (dense inputs like ship spam drifted).
// Only physics is corrected: reloading the full player state reset rotation/effects and looked laggy.
constexpr unsigned CORRECTION_TICKS = 8;

static double leadIn() { return Mod::get()->getSettingValue<double>("lead-in"); }

struct Input {
    unsigned frame;
    int button;
    bool down;
    bool p1;
};

struct Snap {
    Ref<CheckpointObject> cp;
    size_t idx; // inputs.size() when taken
    double time;
    // buttons GD's players were holding: GD releases everything when loading a checkpoint,
    // so the ghost re-presses these at its start
    bool held[2][4] = {};
};

struct Purple {
    Ref<CheckpointObject> cp; // keeps the key pointer alive
    Snap anchor;              // where its ghost starts
    Ref<GameObject> diamond;  // GD's checkpoint object, owned so recoloring never touches freed memory
};

// GD's checkpoint diamond with the outline in the chosen color (the green fill is baked into the sprite)
static CCSprite* purpleGem(float height) {
    auto gem = CCSprite::createWithSpriteFrameName("checkpoint_01_001.png");
    auto outline = CCSprite::createWithSpriteFrameName("checkpoint_01_color_001.png");
    if (!gem || !outline) return nullptr;
    outline->setColor(Mod::get()->getSettingValue<ccColor3B>("purple-color"));
    outline->setPosition(gem->getContentSize() / 2);
    gem->addChild(outline, -1);
    gem->setCascadeOpacityEnabled(true);
    gem->setScale(height / gem->getContentSize().height);
    return gem;
}

struct PlayerFix {
    CCPoint pos;
    double yVelocity = 0;

    // m_position is the physics position; the node position is only what gets drawn
    static PlayerFix of(PlayerObject* p) { return {p->m_position, p->m_yVelocity}; }
    void apply(PlayerObject* p) const {
        p->m_position = pos;
        p->setPosition(pos);
        p->m_yVelocity = yVelocity;
    }
};

struct Correction {
    unsigned tick;
    PlayerFix p1;
    std::optional<PlayerFix> p2;
};

static constexpr auto PURPLE_BUTTON_ID = "purple-checkpoint-button"_spr;

// keeps our on-screen button next to GD's checkpoint buttons, with their scale, visibility and opacity.
// GD positions/fades its buttons after UILayer::init (and from the UI options), so this runs every frame.
static void syncPurpleButton(CCMenu* menu) {
    auto ours = typeinfo_cast<CCMenuItemSpriteExtra*>(menu->getChildByID(PURPLE_BUTTON_ID));
    if (!ours) return;
    CCMenuItemSpriteExtra* left = nullptr;
    CCMenuItemSpriteExtra* right = nullptr;
    for (auto child : CCArrayExt<CCNode*>(menu->getChildren())) {
        auto item = typeinfo_cast<CCMenuItemSpriteExtra*>(child);
        if (!item || item == ours) continue;
        if (!left || item->getPositionX() < left->getPositionX()) left = item;
        if (!right || item->getPositionX() > right->getPositionX()) right = item;
    }
    if (!left) return;
    auto leftImg = typeinfo_cast<CCSprite*>(left->getNormalImage());
    auto ourImg = typeinfo_cast<CCSprite*>(ours->getNormalImage());
    if (!leftImg || !ourImg) return;

    if (ourImg->getScale() != leftImg->getScale()) {
        ourImg->setScale(leftImg->getScale());
        ours->setContentSize(ourImg->getScaledContentSize());
        ourImg->setPosition(ours->getContentSize() / 2);
    }
    float leftW = left->getContentSize().width;
    float gap = right != left
        ? (right->getPositionX() - right->getContentSize().width / 2) - (left->getPositionX() + leftW / 2)
        : 4.f;
    ours->setPosition({left->getPositionX() - leftW / 2 - gap - ours->getContentSize().width / 2, left->getPositionY()});
    ours->setVisible(left->isVisible());
    ourImg->setOpacity(leftImg->getOpacity());
}

class $modify(GhostPlayLayer, PlayLayer) {
public:
    struct Fields {
        std::vector<Input> inputs;
        std::unordered_map<CheckpointObject*, size_t> cpInputIndex; // inputs.size() when the checkpoint was stored
        std::deque<Snap> snaps; // front = newest snapshot at least leadIn() old
        std::unordered_map<CheckpointObject*, Purple> purple;
        bool nextPurple = false;
        bool replaying = false;
        bool dispatching = false;
        size_t cursor = 0;
        Ref<CheckpointObject> pending; // purple checkpoint, held out of the array until handover
        bool ghostHeld[2][4] = {};
        bool realHeld[2][4] = {};
        long long frameCounter = 0;         // rendered frames, for the input buffer
        long long lastRealPress[2][4] = {}; // frameCounter of the player's last press during the ghost
        bool releaseNext[2][4] = {};        // buffered taps to release on the next tick
        std::vector<Correction> corrections; // player states by tick, in tick order
        size_t correctionCursor = 0;
        unsigned lastTickSeen = UINT_MAX;    // processCommands can run more than once per tick
    };

    size_t inputIndexNow() {
        auto f = m_fields.self();
        // while replaying, inputs past the cursor belong to the future of this point
        return f->replaying ? f->cursor : f->inputs.size();
    }

    static bool isHolding(PlayerObject* player, int button) {
        if (!player) return false;
        auto it = player->m_holdingButtons.find(button);
        return it != player->m_holdingButtons.end() && it->second;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        auto f = m_fields.self();
        f->frameCounter++;

        // GD recolors objects every frame, so reapply ours after it
        auto color = Mod::get()->getSettingValue<ccColor3B>("purple-color");
        for (auto& [_, p] : f->purple) {
            if (!p.diamond) p.diamond = p.cp->m_physicalCheckpointObject; // may be set after storeCheckpoint
            if (!p.diamond) continue;
            p.diamond->setColor(color);
            p.diamond->setChildColor(color); // the outline is the color child sprite
        }

        if (m_uiLayer && m_uiLayer->m_checkpointMenu) syncPurpleButton(m_uiLayer->m_checkpointMenu);

        if (!m_isPracticeMode || !m_player1 || m_player1->m_isDead) return;
        double now = m_gameState.m_levelTime;
        double interval = std::max(MIN_SNAP_INTERVAL, leadIn() / SNAPS_PER_WINDOW);
        if (!f->snaps.empty() && now - f->snaps.back().time < interval) return;
        Snap snap{this->createCheckpoint(), inputIndexNow(), now};
        for (int b = 1; b < 4; b++) {
            snap.held[0][b] = isHolding(m_player1, b);
            snap.held[1][b] = m_gameState.m_isDualMode && isHolding(m_player2, b);
        }
        f->snaps.push_back(snap);
        // keep exactly one snapshot older than the window, so there's always one at or before now - lead-in
        while (f->snaps.size() > 1 && now - f->snaps[1].time >= leadIn()) f->snaps.pop_front();
    }

    void storeCheckpoint(CheckpointObject* cp) {
        PlayLayer::storeCheckpoint(cp);
        auto f = m_fields.self();
        f->cpInputIndex[cp] = inputIndexNow();
        if (!f->nextPurple) return;
        f->nextPurple = false;
        f->purple[cp] = {cp, anchorFor(m_gameState.m_levelTime - leadIn()), cp->m_physicalCheckpointObject};
    }

    // the snapshot closest to the requested start time (the window holds the one just before and after it)
    Snap anchorFor(double target) {
        auto f = m_fields.self();
        if (f->snaps.empty()) return {};
        Snap const* best = &f->snaps.front();
        for (auto& snap : f->snaps)
            if (std::abs(snap.time - target) < std::abs(best->time - target)) best = &snap;
        return *best;
    }

    void placePurpleCheckpoint() {
        auto f = m_fields.self();
        if (!m_isPracticeMode || f->replaying || m_isPaused || !m_player1 || m_player1->m_isDead) return;
        // stays set until GD really stores it: GD can defer placement (e.g. mid-air)
        f->nextPurple = true;
        this->markCheckpoint(); // same path as the normal checkpoint button
    }

    void restorePending() {
        auto f = m_fields.self();
        if (f->pending) m_checkpointArray->addObject(f->pending);
        f->pending = nullptr;
        f->replaying = false;
    }

    void removeCheckpoint(bool first) {
        auto f = m_fields.self();
        // during the ghost the purple checkpoint is outside the array, so we'd delete the wrong one
        if (f->replaying || !m_checkpointArray || m_checkpointArray->count() == 0) return;
        auto cp = static_cast<CheckpointObject*>(first ? m_checkpointArray->objectAtIndex(0) : m_checkpointArray->lastObject());
        f->purple.erase(cp);
        f->cpInputIndex.erase(cp);
        PlayLayer::removeCheckpoint(first);
    }

    void removeAllCheckpoints() {
        auto f = m_fields.self();
        f->replaying = false; // e.g. practice turned off during the ghost
        f->pending = nullptr;
        f->purple.clear();
        f->cpInputIndex.clear();
        PlayLayer::removeAllCheckpoints();
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        // the ghost can't die: whatever drift it has is fixed by the exact load at handover
        // some deaths (falling, crushing) pass no object: only GD's anticheat spike may get through
        if (m_fields->replaying && !(object && object == m_anticheatSpike)) return;
        PlayLayer::destroyPlayer(player, object);
    }

    void resetLevel() {
        auto f = m_fields.self();
        if (f->replaying) restorePending(); // reset during the ghost: keep the checkpoint
        f->lastTickSeen = UINT_MAX;
        f->nextPurple = false;   // a deferred purple placement dies with the attempt

        auto count = m_checkpointArray ? m_checkpointArray->count() : 0;
        if (!m_isPracticeMode || count == 0) {
            f->inputs.clear();
            f->snaps.clear();
            f->corrections.clear();
            return PlayLayer::resetLevel();
        }

        auto latest = static_cast<CheckpointObject*>(m_checkpointArray->lastObject());
        if (auto it = f->cpInputIndex.find(latest); it != f->cpInputIndex.end())
            f->inputs.resize(it->second); // drop the inputs of the attempt that just died
        auto latestTick = latest->m_gameState.m_currentProgress;
        while (!f->corrections.empty() && f->corrections.back().tick > latestTick) f->corrections.pop_back();

        auto purpleIt = f->purple.find(latest);
        if (purpleIt == f->purple.end()) {
            PlayLayer::resetLevel(); // green checkpoint: vanilla respawn
            return dropFutureSnaps();
        }

        auto anchor = purpleIt->second.anchor;
        if (!anchor.cp || leadIn() <= 0) {
            PlayLayer::resetLevel(); // no ghost wanted (or possible): plain respawn at the purple checkpoint
            return dropFutureSnaps();
        }
        f->pending = latest;
        m_checkpointArray->removeLastObject();
        m_checkpointArray->addObject(anchor.cp); // resetLevel loads the last checkpoint in the array
        // ghost mode on BEFORE the reset: GD re-presses held buttons during resetLevel
        f->cursor = anchor.idx;
        f->correctionCursor = 0;
        f->replaying = true;
        PlayLayer::resetLevel();
        m_checkpointArray->removeObject(anchor.cp);
        dropFutureSnaps();

        // the ghost starts from a clean, button-free state: only recorded inputs drive it
        m_queuedButtons.clear();
        if (m_player1) m_player1->releaseAllButtons();
        if (m_player2) m_player2->releaseAllButtons();
        std::memset(f->ghostHeld, 0, sizeof(f->ghostHeld));
        // re-press what was held at the snapshot (GD released it while loading)
        for (int p = 0; p < 2; p++)
            for (int b = 1; b < 4; b++)
                if (anchor.held[p][b]) ghostPress({m_gameState.m_currentProgress, b, true, p == 0});
        for (auto& p : f->lastRealPress)
            for (auto& v : p) v = -1'000'000;
        // GD re-presses what IT thinks is held during resetLevel, which can be stale (a release while dead
        // never reaches handleButton). Only presses made during the ghost count for the handover.
        std::memset(f->realHeld, 0, sizeof(f->realHeld));
    }

    // snapshots taken after the point we respawned at belong to the dead attempt
    void dropFutureSnaps() {
        auto f = m_fields.self();
        while (!f->snaps.empty() && f->snaps.back().time > m_gameState.m_levelTime) f->snaps.pop_back();
    }

    void ghostPress(Input const& in) {
        auto f = m_fields.self();
        f->ghostHeld[in.p1 ? 0 : 1][in.button] = in.down;
        f->dispatching = true;
        this->handleButton(in.down, in.button, in.p1);
        f->dispatching = false;
    }

    // called at the start of every processCommands, before GD's own step
    void onTickStart() {
        auto f = m_fields.self();
        auto tick = m_gameState.m_currentProgress;
        if (tick == f->lastTickSeen) return;
        f->lastTickSeen = tick;

        if (f->replaying) {
            auto& c = f->corrections;
            while (f->correctionCursor < c.size() && c[f->correctionCursor].tick < tick) f->correctionCursor++;
            if (f->correctionCursor < c.size() && c[f->correctionCursor].tick == tick) {
                // same call site as the save below, so this restores an exact match
                auto& corr = c[f->correctionCursor];
                if (m_player1) corr.p1.apply(m_player1);
                if (m_gameState.m_isDualMode && m_player2 && corr.p2) corr.p2->apply(m_player2);
            }
            return stepGhost();
        }

        flushBufferedTaps();
        if (!m_isPracticeMode || !m_player1 || m_player1->m_isDead) return;
        if (!f->corrections.empty() && tick < f->corrections.back().tick + CORRECTION_TICKS) return;
        Correction corr{tick, PlayerFix::of(m_player1), std::nullopt};
        if (m_gameState.m_isDualMode && m_player2) corr.p2 = PlayerFix::of(m_player2);
        f->corrections.push_back(corr);
    }

    void stepGhost() {
        auto f = m_fields.self();
        auto now = m_gameState.m_currentProgress;
        while (f->cursor < f->inputs.size() && f->inputs[f->cursor].frame <= now) {
            ghostPress(f->inputs[f->cursor++]);
        }
        if (now < f->pending->m_gameState.m_currentProgress) return;

        Ref<CheckpointObject> target = f->pending;
        restorePending();
        // exact player state of the purple checkpoint. Player-only: a full level load costs 40-85ms
        // (visible lag) and objects follow level time, which already matches
        if (m_player1 && target->m_player1Checkpoint) {
            float drift = m_player1->getPosition().getDistance(target->m_player1Checkpoint->m_position);
            if (drift > 1.f) log::info("ghost drifted {:.1f} units from the checkpoint", drift);
            m_player1->loadFromCheckpoint(target->m_player1Checkpoint);
        }
        if (m_gameState.m_isDualMode && m_player2 && target->m_player2Checkpoint)
            m_player2->loadFromCheckpoint(target->m_player2Checkpoint);
        // hand over: held during the ghost -> hold now; pressed in the last few frames -> click now.
        // These go through the normal (recorded) input path so later ghosts replay them too.
        auto buffer = Mod::get()->getSettingValue<int64_t>("input-buffer");
        for (int p = 0; p < 2; p++)
            for (int b = 1; b < 4; b++) {
                bool hold = f->realHeld[p][b];
                bool tap = !hold && f->frameCounter - f->lastRealPress[p][b] <= buffer;
                if (f->ghostHeld[p][b]) this->handleButton(false, b, p == 0);
                if (!hold && !tap) continue;
                this->handleButton(true, b, p == 0);
                if (tap) {
                    f->realHeld[p][b] = false;
                    f->releaseNext[p][b] = true;
                }
            }
    }

    void flushBufferedTaps() {
        auto f = m_fields.self();
        for (int p = 0; p < 2; p++)
            for (int b = 1; b < 4; b++) {
                if (!f->releaseNext[p][b]) continue;
                f->releaseNext[p][b] = false;
                if (!f->realHeld[p][b]) this->handleButton(false, b, p == 0); // skip if they pressed again meanwhile
            }
    }
};

class $modify(GJBaseGameLayer) {
    static GhostPlayLayer* ghostLayer(GJBaseGameLayer* self) {
        auto pl = PlayLayer::get();
        return pl == self ? static_cast<GhostPlayLayer*>(pl) : nullptr;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = ghostLayer(this);
        if (!pl || button < 1 || button > 3) return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        auto f = pl->m_fields.self();
        if (f->dispatching) return GJBaseGameLayer::handleButton(down, button, isPlayer1);

        f->realHeld[isPlayer1 ? 0 : 1][button] = down;
        if (f->replaying) {
            if (down) f->lastRealPress[isPlayer1 ? 0 : 1][button] = f->frameCounter;
            return; // the ghost is driving
        }
        f->inputs.push_back({m_gameState.m_currentProgress, button, down, isPlayer1});
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (auto pl = ghostLayer(this)) pl->onTickStart();
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

static void placePurple() {
    if (auto pl = PlayLayer::get()) static_cast<GhostPlayLayer*>(pl)->placePurpleCheckpoint();
}

$on_mod(Loaded) {
    KeybindSettingPressedEventV3(Mod::get(), "purple-key").listen([](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) placePurple();
        return false;
    }).leak();
}

// on-screen button next to GD's practice checkpoint buttons (needed on mobile); placed by syncPurpleButton
class $modify(GhostUILayer, UILayer) {
    bool init(GJBaseGameLayer* layer) {
        if (!UILayer::init(layer)) return false;
        if (!m_checkpointMenu) return true;
        auto plate = CCSprite::createWithSpriteFrameName("GJ_checkpointBtn_001.png");
        auto gem = purpleGem(plate->getContentSize().height * 0.69f);
        if (!plate || !gem) return true;
        // sits exactly on the diamond baked into GD's button plate, adding the colored outline
        gem->setPosition(plate->getContentSize() / 2);
        plate->addChild(gem);
        plate->setCascadeOpacityEnabled(true); // GD's opacity setting must fade the diamond too
        auto btn = CCMenuItemSpriteExtra::create(plate, this, menu_selector(GhostUILayer::onPurpleCheck));
        btn->setID(PURPLE_BUTTON_ID);
        m_checkpointMenu->addChild(btn);
        return true;
    }

    void onPurpleCheck(CCObject*) { placePurple(); }
};

class $modify(GhostPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = this->getChildByIDRecursive("right-button-menu"); // lives inside main-layer
        if (!menu) {
            for (auto child : CCArrayExt<CCNode*>(this->getChildren())) log::info("PauseLayer child id: '{}'", child->getID());
            auto win = CCDirector::get()->getWinSize();
            menu = CCMenu::create();
            menu->setPosition({win.width - 30.f, win.height - 30.f});
            this->addChild(menu, 10);
        }
        auto spr = CCSprite::createWithSpriteFrameName("GJ_optionsBtn_001.png");
        spr->setScale(0.57f);
        // purple checkpoint diamond on top of the gear, so it reads as this mod's menu
        if (auto gem = purpleGem(spr->getContentSize().height * 0.6f)) {
            gem->setPosition(spr->getContentSize() / 2);
            spr->addChild(gem);
        }
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(GhostPauseLayer::onGhostSettings));
        btn->setID("ghost-settings-button"_spr);
        menu->addChild(btn);
        menu->updateLayout();
    }

    void onGhostSettings(CCObject*) {
        openSettingsPopup(Mod::get(), false);
    }
};
