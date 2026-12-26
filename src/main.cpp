#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/ui/MDTextArea.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/cocos.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/general.hpp>
#include <asp/fs/std.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

using namespace geode::prelude;
namespace sfs = std::filesystem;

namespace {

constexpr int VARIANT_COUNT = 20;
constexpr float EXPLOSION_SIZE = 90.f;

enum class MediaKind { Image, Audio };

// ---------------------------------------------------------------- Paths

std::string toUtf8(sfs::path const& path) {
    auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

sfs::path fromUtf8(std::string const& text) {
    return sfs::path(std::u8string(text.begin(), text.end()));
}

sfs::path saveDir() {
    return Mod::get()->getSaveDir().toStdPath().unwrapOr(sfs::path{});
}

sfs::path customDir() { return saveDir() / "Custom Explosion"; }
sfs::path slotsDir() { return saveDir() / "Saved Slots"; }
sfs::path slotsFile() { return saveDir() / "slots.json"; }
sfs::path slotDir(int id) { return slotsDir() / std::to_string(id); }

void ensureModFolders() {
    std::error_code ec;
    sfs::create_directories(customDir(), ec);
    if (ec) log::warn("Cannot create custom folder: {}", ec.message());
    ec.clear();
    sfs::create_directories(slotsDir(), ec);
    if (ec) log::warn("Cannot create slots folder: {}", ec.message());
}

bool isFile(sfs::path const& path) {
    std::error_code ec;
    return sfs::is_regular_file(path, ec);
}

bool hasKind(sfs::path const& path, MediaKind kind) {
    auto ext = toUtf8(path.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (kind == MediaKind::Image) {
        return ext == ".png" || ext == ".jpg" || ext == ".jpeg";
    }
    return ext == ".mp3" || ext == ".wav" || ext == ".ogg" || ext == ".flac";
}

std::vector<sfs::path> listMedia(sfs::path const& dir, MediaKind kind) {
    std::vector<sfs::path> result;
    std::error_code ec;
    for (sfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        auto path = it->path();
        if (isFile(path) && hasKind(path, kind)) result.push_back(path);
    }
    return result;
}

// Newest file of the given kind, if any
std::optional<sfs::path> scanKind(MediaKind kind) {
    std::optional<sfs::path> best;
    sfs::file_time_type bestTime{};
    for (auto const& path : listMedia(customDir(), kind)) {
        std::error_code ec;
        auto time = sfs::last_write_time(path, ec);
        if (ec) continue;
        if (!best || time > bestTime) {
            best = path;
            bestTime = time;
        }
    }
    return best;
}

struct FolderScan {
    std::optional<sfs::path> image;
    std::optional<sfs::path> audio;
};

FolderScan scanCustomFolder() {
    ensureModFolders();
    return { scanKind(MediaKind::Image), scanKind(MediaKind::Audio) };
}

void forgetTexture(sfs::path const& path) {
    auto key = toUtf8(path);
    CCTextureCache::sharedTextureCache()->removeTextureForKey(key.c_str());
}

void clearMedia(MediaKind kind) {
    for (auto const& path : listMedia(customDir(), kind)) {
        if (kind == MediaKind::Image) forgetTexture(path);
        std::error_code ec;
        sfs::remove(path, ec);
        if (ec) log::warn("Cannot remove old file: {}", ec.message());
    }
}

bool copyFile(sfs::path const& from, sfs::path const& to) {
    std::error_code ec;
    sfs::copy_file(from, to, sfs::copy_options::overwrite_existing, ec);
    if (ec) log::warn("Copy failed: {}", ec.message());
    return !ec;
}

void notify(char const* text, NotificationIcon icon) {
    Notification::create(text, icon)->show();
}

// ---------------------------------------------------------------- Active state

int currentVariant() {
    auto value = Mod::get()->getSavedValue<int64_t>("variant", 1);
    return static_cast<int>(std::clamp<int64_t>(value, 1, VARIANT_COUNT));
}

bool variantForced() { return Mod::get()->getSavedValue<bool>("use-variant", false); }
bool defaultAudioForced() { return Mod::get()->getSavedValue<bool>("default-audio", false); }

void setVariant(int index) { Mod::get()->setSavedValue<int64_t>("variant", index); }
void setVariantForced(bool value) { Mod::get()->setSavedValue<bool>("use-variant", value); }
void setDefaultAudioForced(bool value) { Mod::get()->setSavedValue<bool>("default-audio", value); }

std::optional<sfs::path> activeImage(FolderScan const& scan) {
    if (variantForced()) return std::nullopt;
    return scan.image;
}

std::optional<sfs::path> activeAudio(FolderScan const& scan) {
    if (defaultAudioForced()) return std::nullopt;
    return scan.audio;
}

// ---------------------------------------------------------------- Sprites and audio

CCSprite* validSprite(CCSprite* sprite) {
    if (!sprite || sprite->isUsingFallback()) return nullptr;
    auto size = sprite->getContentSize();
    if (size.width <= 0.f || size.height <= 0.f) return nullptr;
    return sprite;
}

CCSprite* modSprite(std::string const& file) {
    auto name = Mod::get()->expandSpriteName(file);
    return validSprite(CCSprite::create(name.c_str()));
}

CCSprite* fileSprite(sfs::path const& path) {
    auto key = toUtf8(path);
    CCTextureCache::sharedTextureCache()->removeTextureForKey(key.c_str());
    return validSprite(CCSprite::create(key.c_str()));
}

void fitSprite(CCSprite* sprite, float target) {
    auto size = sprite->getContentSize();
    sprite->setScale(target / std::max(size.width, size.height));
}

// Copies audio to a name that changes with its content, so FMOD never plays a stale cache
std::string cacheSafeAudio(sfs::path const& source) {
    std::error_code ec;
    auto size = sfs::file_size(source, ec);
    if (ec) return toUtf8(source);
    auto time = sfs::last_write_time(source, ec);
    if (ec) return toUtf8(source);

    auto dir = saveDir() / "Audio Cache";
    sfs::create_directories(dir, ec);
    if (ec) return toUtf8(source);

    auto name = fmt::format(
        "{}_{}", static_cast<unsigned long long>(size),
        static_cast<long long>(time.time_since_epoch().count())
    );
    auto target = dir / fromUtf8(name);
    target += source.extension();

    if (!isFile(target) && !copyFile(source, target)) return toUtf8(source);
    return toUtf8(target);
}

void playExplosionSound(FolderScan const& scan) {
    std::string path;
    if (auto custom = activeAudio(scan)) {
        path = cacheSafeAudio(*custom);
    }
    else {
        auto name = Mod::get()->expandSpriteName("default_boom.ogg");
        std::string full = CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), false);
        // Built-in GD sound as a safety net while the mod asset is missing
        path = isFile(fromUtf8(full)) ? full : "explode_11.ogg";
    }
    FMODAudioEngine::sharedEngine()->playEffect(path);
}

// ---------------------------------------------------------------- Visual effects

void useAdditive(CCDrawNode* node) {
    ccBlendFunc blend = { GL_SRC_ALPHA, GL_ONE };
    node->setBlendFunc(blend);
}

class ShockRing : public CCNode {
protected:
    CCDrawNode* m_draw = nullptr;
    float m_time = 0.f;
    float m_delay = 0.f;
    float m_radius = 0.f;
    ccColor3B m_color{};

    bool init(float radius, float delay, ccColor3B color) {
        if (!CCNode::init()) return false;
        m_radius = radius;
        m_delay = delay;
        m_color = color;
        m_draw = CCDrawNode::create();
        useAdditive(m_draw);
        this->addChild(m_draw);
        this->scheduleUpdate();
        return true;
    }

    void update(float dt) override {
        constexpr float duration = .34f;
        m_time += dt;
        if (m_time < m_delay) return;

        float t = (m_time - m_delay) / duration;
        m_draw->clear();
        if (t >= 1.f) {
            this->unscheduleUpdate();
            this->removeFromParent();
            return;
        }

        float eased = 1.f - std::pow(1.f - t, 3.f);
        float radius = 8.f + (m_radius - 8.f) * eased;

        constexpr int segments = 40;
        CCPoint points[segments];
        for (int i = 0; i < segments; ++i) {
            float angle = 2.f * std::numbers::pi_v<float> * i / segments;
            points[i] = ccp(std::cos(angle) * radius, std::sin(angle) * radius);
        }

        ccColor4F fill = { 0.f, 0.f, 0.f, 0.f };
        ccColor4F border = {
            m_color.r / 255.f, m_color.g / 255.f, m_color.b / 255.f, .75f * (1.f - t)
        };
        m_draw->drawPolygon(points, segments, fill, 2.8f * (1.f - t) + .4f, border);
    }

public:
    static ShockRing* create(float radius, float delay, ccColor3B color) {
        auto node = new ShockRing();
        if (node->init(radius, delay, color)) {
            node->autorelease();
            return node;
        }
        delete node;
        return nullptr;
    }
};

CCDrawNode* createStar(int spikes, float outer, float inner, ccColor4F color) {
    auto node = CCDrawNode::create();
    useAdditive(node);
    ccColor4F none = { 0.f, 0.f, 0.f, 0.f };
    float step = std::numbers::pi_v<float> / spikes;
    for (int i = 0; i < spikes * 2; ++i) {
        float a = step * i;
        float b = step * (i + 1);
        float ra = i % 2 == 0 ? outer : inner;
        float rb = i % 2 == 0 ? inner : outer;
        CCPoint triangle[3] = {
            ccp(0.f, 0.f),
            ccp(std::cos(a) * ra, std::sin(a) * ra),
            ccp(std::cos(b) * rb, std::sin(b) * rb)
        };
        node->drawPolygon(triangle, 3, color, 0.f, none);
    }
    return node;
}

void popAndVanish(CCNode* node, float delay, float spin) {
    node->setScale(.2f);
    node->runAction(CCSequence::create(
        CCDelayTime::create(delay),
        CCEaseBackOut::create(CCScaleTo::create(.18f, 1.f)),
        CCEaseSineIn::create(CCScaleTo::create(.22f, 0.f)),
        CCRemoveSelf::create(),
        nullptr
    ));
    node->runAction(CCRotateBy::create(delay + .4f, spin));
}

void addSparks(CCNode* root, ccColor3B tint) {
    constexpr int count = 12;
    for (int i = 0; i < count; ++i) {
        float angle = 2.f * std::numbers::pi_v<float> * i / count + CCRANDOM_0_1() * .4f;
        float distance = 45.f + CCRANDOM_0_1() * 30.f;
        float size = 3.f + CCRANDOM_0_1() * 2.5f;

        auto spark = CCDrawNode::create();
        useAdditive(spark);
        CCPoint diamond[4] = {
            ccp(size * 2.f, 0.f), ccp(0.f, size * .6f), ccp(-size, 0.f), ccp(0.f, -size * .6f)
        };
        ccColor4F fill = { tint.r / 255.f, tint.g / 255.f, tint.b / 255.f, .9f };
        ccColor4F none = { 0.f, 0.f, 0.f, 0.f };
        spark->drawPolygon(diamond, 4, fill, 0.f, none);
        spark->setRotation(-CC_RADIANS_TO_DEGREES(angle));
        root->addChild(spark, 3);

        float duration = .32f + CCRANDOM_0_1() * .14f;
        auto offset = ccp(std::cos(angle) * distance, std::sin(angle) * distance);
        spark->runAction(CCEaseExponentialOut::create(CCMoveBy::create(duration, offset)));
        spark->runAction(CCSequence::create(
            CCEaseSineIn::create(CCScaleTo::create(duration, 0.f)),
            CCRemoveSelf::create(),
            nullptr
        ));
    }
}

void spawnExplosion(CCNode* parent, CCPoint const& position, int zOrder, FolderScan const& scan) {
    if (!parent) return;

    int variant = currentVariant();
    CCSprite* sprite = nullptr;
    if (auto image = activeImage(scan)) sprite = fileSprite(*image);
    if (!sprite) sprite = modSprite(fmt::format("mod_exp_{}.png", variant));

    auto root = CCNode::create();
    root->setPosition(position);
    parent->addChild(root, zOrder);

    // Each variant gets its own hue for rings, sparks and the fallback burst
    static ccColor3B const palette[] = {
        { 255, 170, 60 }, { 80, 200, 255 }, { 190, 110, 255 }, { 110, 255, 140 }, { 255, 90, 120 }
    };
    ccColor3B tint = palette[(variant - 1) % 5];

    if (auto ring = ShockRing::create(68.f, 0.f, tint)) root->addChild(ring, 1);
    if (auto ring = ShockRing::create(48.f, .07f, ccWHITE)) root->addChild(ring, 1);

    auto flash = createStar(12, 34.f, 24.f, { 1.f, 1.f, 1.f, .55f });
    root->addChild(flash, 0);
    popAndVanish(flash, 0.f, 20.f);

    if (sprite) {
        fitSprite(sprite, EXPLOSION_SIZE);
        float base = sprite->getScale();
        float tilt = CCRANDOM_MINUS1_1() * 10.f;
        sprite->setScale(base * .3f);
        sprite->setRotation(tilt - 8.f);
        root->addChild(sprite, 2);

        sprite->runAction(CCSequence::create(
            CCEaseBackOut::create(CCScaleTo::create(.2f, base)),
            CCEaseSineOut::create(CCScaleTo::create(.36f, base * 1.16f)),
            nullptr
        ));
        sprite->runAction(CCEaseSineOut::create(CCRotateTo::create(.56f, tilt + 6.f)));
        sprite->runAction(CCSequence::create(
            CCDelayTime::create(.28f),
            CCFadeOut::create(.28f),
            nullptr
        ));
    }
    else {
        ccColor4F outer = { tint.r / 255.f, tint.g / 255.f, tint.b / 255.f, .8f };
        auto big = createStar(10, 46.f, 22.f, outer);
        auto mid = createStar(8, 30.f, 16.f, { 1.f, .85f, .35f, .85f });
        auto core = createStar(16, 15.f, 12.f, { 1.f, 1.f, 1.f, .9f });
        root->addChild(big, 2);
        root->addChild(mid, 2);
        root->addChild(core, 2);
        popAndVanish(big, 0.f, 35.f);
        popAndVanish(mid, .03f, -45.f);
        popAndVanish(core, .05f, 25.f);
    }

    addSparks(root, tint);

    root->runAction(CCSequence::create(
        CCDelayTime::create(.8f),
        CCRemoveSelf::create(),
        nullptr
    ));
}

// ---------------------------------------------------------------- Slot storage

struct Slot {
    int id = 0;
    std::string name;
    bool useModVariant = true;
    int variantIndex = 1;
    std::string imageFile;
    std::string audioFile;
};

// Returns nullopt when slots.json exists but is unreadable, so it is never overwritten
std::optional<std::vector<Slot>> loadSlots() {
    ensureModFolders();
    std::vector<Slot> slots;
    std::error_code ec;
    if (!sfs::exists(slotsFile(), ec)) {
        if (ec) return std::nullopt;
        return slots;
    }

    std::ifstream stream(slotsFile(), std::ios::binary);
    if (!stream) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());

    auto parsed = matjson::parse(text);
    if (!parsed.isOk()) return std::nullopt;
    matjson::Value root = parsed.unwrap();
    if (!root.isArray()) return std::nullopt;

    for (auto const& item : root) {
        Slot slot;
        slot.id = static_cast<int>(item["id"].asInt().unwrapOr(0));
        if (slot.id <= 0) continue;
        slot.name = item["name"].asString().unwrapOr(fmt::format("Slot {}", slot.id));
        slot.useModVariant = item["useModVariant"].asBool().unwrapOr(true);
        slot.variantIndex = std::clamp(
            static_cast<int>(item["variantIndex"].asInt().unwrapOr(1)), 1, VARIANT_COUNT
        );
        slot.imageFile = item["imageFile"].asString().unwrapOr("");
        slot.audioFile = item["audioFile"].asString().unwrapOr("");
        slots.push_back(std::move(slot));
    }
    return slots;
}

bool storeSlots(std::vector<Slot> const& slots) {
    ensureModFolders();
    matjson::Value root = matjson::Value::array();
    for (auto const& slot : slots) {
        matjson::Value item = matjson::Value::object();
        item["id"] = slot.id;
        item["name"] = slot.name;
        item["useModVariant"] = slot.useModVariant;
        item["variantIndex"] = slot.variantIndex;
        item["imageFile"] = slot.imageFile;
        item["audioFile"] = slot.audioFile;
        root.push(std::move(item));
    }

    auto temp = saveDir() / "slots.json.tmp";
    {
        std::ofstream stream(temp, std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        stream << root.dump();
        stream.flush();
        if (!stream) return false;
    }
    std::error_code ec;
    sfs::rename(temp, slotsFile(), ec);
    if (ec) {
        log::warn("Cannot write slots.json: {}", ec.message());
        return false;
    }
    return true;
}

int nextSlotId(std::vector<Slot> const& slots) {
    int id = 0;
    for (auto const& slot : slots) id = std::max(id, slot.id);
    return id + 1;
}

bool saveCurrentAsSlot(std::string name) {
    ensureModFolders();
    auto slots = loadSlots();
    if (!slots) return false;

    auto scan = scanCustomFolder();
    Slot slot;
    slot.id = nextSlotId(*slots);
    slot.name = name.empty() ? fmt::format("Slot {}", slot.id) : std::move(name);
    slot.variantIndex = currentVariant();

    auto dir = slotDir(slot.id);
    std::error_code ec;
    sfs::remove_all(dir, ec);
    ec.clear();
    sfs::create_directories(dir, ec);
    if (ec) return false;

    if (auto image = activeImage(scan)) {
        if (!copyFile(*image, dir / image->filename())) return false;
        slot.useModVariant = false;
        slot.imageFile = toUtf8(image->filename());
    }
    if (auto audio = activeAudio(scan)) {
        if (!copyFile(*audio, dir / audio->filename())) return false;
        slot.audioFile = toUtf8(audio->filename());
    }

    slots->push_back(std::move(slot));
    return storeSlots(*slots);
}

bool applySlot(Slot const& slot) {
    ensureModFolders();
    auto dir = slotDir(slot.id);
    auto imageName = fromUtf8(slot.imageFile).filename();
    auto audioName = fromUtf8(slot.audioFile).filename();

    // Verify everything before touching the active folder
    if (!slot.useModVariant && (imageName.empty() || !isFile(dir / imageName))) return false;
    if (!audioName.empty() && !isFile(dir / audioName)) return false;

    clearMedia(MediaKind::Image);
    clearMedia(MediaKind::Audio);

    if (!slot.useModVariant) {
        if (!copyFile(dir / imageName, customDir() / imageName)) return false;
        forgetTexture(customDir() / imageName);
    }
    if (!audioName.empty() && !copyFile(dir / audioName, customDir() / audioName)) return false;

    setVariant(slot.variantIndex);
    setVariantForced(slot.useModVariant);
    setDefaultAudioForced(audioName.empty());
    return true;
}

// ---------------------------------------------------------------- File picker

void refreshMainPopup();

void importFile(sfs::path const& source, MediaKind kind) {
    ensureModFolders();
    if (!isFile(source) || !hasKind(source, kind)) {
        notify("Unsupported or unreadable file.", NotificationIcon::Error);
        return;
    }

    // Stage first: the picked file may already live inside the active folder
    auto name = source.filename();
    auto staged = saveDir() / "import.tmp";
    if (!copyFile(source, staged)) {
        notify("Could not copy the file.", NotificationIcon::Error);
        return;
    }

    clearMedia(kind);
    bool copied = copyFile(staged, customDir() / name);
    std::error_code ec;
    sfs::remove(staged, ec);

    if (!copied) {
        notify("Could not copy the file.", NotificationIcon::Error);
        return;
    }

    if (kind == MediaKind::Image) {
        forgetTexture(customDir() / name);
        setVariantForced(false);
        notify("Image applied!", NotificationIcon::Success);
    }
    else {
        setDefaultAudioForced(false);
        notify("Audio applied!", NotificationIcon::Success);
    }
    refreshMainPopup();
}

void pickMedia(MediaKind kind) {
    ensureModFolders(
