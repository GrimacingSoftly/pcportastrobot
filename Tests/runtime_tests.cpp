#include "hybrid/cheats/astroCheatRuntime.h"
#include "fake_game.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using astro::cheats::Cheat;
namespace cheats = astro::cheats;
namespace runtime = astro::cheats::runtime;

namespace {

int g_failures = 0;

void Check(bool condition, const char* name) {
    if (!condition) {
        std::fprintf(stdout, "FAIL: %s\n", name);
        ++g_failures;
    }
}

bool Near(float a, float b) {
    return std::fabs(a - b) < 0.001f;
}

// Real memory the nodes live in, addressed like the game's heap.
struct RealMemory {
    uint8_t* block = nullptr;
    size_t size = 0;

    explicit RealMemory(size_t bytes) : size(bytes) {
        block = static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    ~RealMemory() { VirtualFree(block, 0, MEM_RELEASE); }
    uintptr_t Base() const { return reinterpret_cast<uintptr_t>(block); }
    uintptr_t End() const { return Base() + size; }
    unsigned char* At(uintptr_t address) { return reinterpret_cast<unsigned char*>(address); }
};

// SizeOfImage of the relinked executable without and with Intel conversion (.amdstub).
constexpr uint32_t kAmdImageSize = 0x1068b000u;
constexpr uint32_t kIntelImageSize = 0x107b3000u;

// The synthetic executable: x64 headers with the game's code and data sections, the code the runtime
// compares and the global pointers, committed page by page inside a reserved range.
struct FakeImage {
    static constexpr uint32_t kReserved = 0x10223000u;
    uint8_t* base = nullptr;

    explicit FakeImage(uint32_t size_of_image = kAmdImageSize) {
        base = static_cast<uint8_t*>(VirtualAlloc(nullptr, kReserved, MEM_RESERVE, PAGE_NOACCESS));
        Commit(0, 0x1000);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        dos->e_magic = IMAGE_DOS_SIGNATURE;
        dos->e_lfanew = 0x80;
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + 0x80);
        nt->Signature = IMAGE_NT_SIGNATURE;
        nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
        nt->FileHeader.NumberOfSections = 2;
        nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
        nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        nt->OptionalHeader.SizeOfImage = size_of_image;
        IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
        sections[0].VirtualAddress = 0x00010000u;
        sections[0].Misc.VirtualSize = 0x074be000u;
        sections[0].Characteristics = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
        sections[1].VirtualAddress = 0x08e6c000u;
        sections[1].Misc.VirtualSize = 0x06689000u;
        sections[1].Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
        for (const cheats::ImageBytes& check : cheats::kImageChecks) {
            Commit(check.rva, 16 + check.bytes.size());
            std::memcpy(base + check.rva, check.bytes.data(), check.bytes.size());
            if (check.global_rva != 0) {
                const int32_t displacement = static_cast<int32_t>(check.global_rva) - static_cast<int32_t>(check.rva + 7);
                std::memcpy(base + check.rva + 3, &displacement, sizeof(displacement));
            }
        }
        for (const uint32_t rva : {cheats::kHeroRva, cheats::kHeroMoveRva, cheats::kHeroSpeedRva,
                                   cheats::kHeroJumpRva, cheats::kHoverRva, cheats::kGameManagerRva}) {
            Commit(rva, 8);
        }
    }

    ~FakeImage() { VirtualFree(base, 0, MEM_RELEASE); }

    uintptr_t Base() const { return reinterpret_cast<uintptr_t>(base); }

    void Commit(uint32_t rva, size_t length) {
        const uintptr_t start = (reinterpret_cast<uintptr_t>(base) + rva) & ~uintptr_t{0xfff};
        const uintptr_t end = reinterpret_cast<uintptr_t>(base) + rva + length;
        VirtualAlloc(reinterpret_cast<void*>(start), end - start, MEM_COMMIT, PAGE_READWRITE);
    }

    void SetGlobal(uint32_t rva, uintptr_t value) { std::memcpy(base + rva, &value, sizeof(value)); }
};

void Pump(int ticks) {
    for (int i = 0; i < ticks; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(11));
        runtime::GameThreadTick();
    }
}

template <typename T>
T Read(uintptr_t address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}

template <typename T>
void Write(uintptr_t address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(value));
}

float FloatOf(uintptr_t node) { return Read<float>(node + cheats::kParamValue); }
uint8_t BoolOf(uintptr_t node) { return Read<uint8_t>(node + cheats::kParamBoolValue); }

template <typename Done>
bool PumpUntil(Done done, int max_ticks = 200) {
    for (int i = 0; i < max_ticks && !done(); ++i) Pump(1);
    return done();
}

std::string StatusText() {
    char text[192] = {};
    runtime::StatusLine(text, sizeof(text));
    return text;
}

bool Is(cheats::Availability availability) {
    return runtime::Status() == availability;
}

void PublishGameplayRoots(FakeImage& image, const fake_game::TreeAddresses& tree) {
    image.SetGlobal(cheats::kHeroRva, tree.hero);
    image.SetGlobal(cheats::kHoverRva, tree.hover);
}

// Every case where the runtime must refuse or wait, before the supported image is offered. The images
// stay reserved together: the runtime keeps one verdict per image base.
void TestUnavailability(const fake_game::TreeAddresses& tree) {
    FakeImage other;
    FakeImage misplaced;
    FakeImage late;
    FakeImage intel(kIntelImageSize);
    Check(Is(cheats::Availability::NotStarted) && StatusText().starts_with("Runtime initialization failed"),
          "before the first game tick the menu names the runtime as not started");

    {
        PublishGameplayRoots(other, tree);
        const cheats::ImageBytes& getter = cheats::kImageChecks[8];
        other.base[getter.rva + 2] ^= 0xffu;
        runtime::UseImageForTesting(other.Base());
        Check(PumpUntil([] { return Is(cheats::Availability::ExecutableRejected); }), "a foreign executable is rejected");
        Check(runtime::SupportedMask() == 0, "a rejected executable offers no cheat");
        Check(StatusText().find("signature mismatch (Param getter)") != std::string::npos,
              "the menu names the signature that failed");
        Pump(5);
        Check(Near(FloatOf(tree.speed_base), 8.0f) && Near(FloatOf(tree.jump_min), 1.5f) &&
                  Near(FloatOf(tree.duration), 1.5f) && BoolOf(tree.invincible) == 0,
              "nothing is written through a rejected executable even though its globals look valid");
        runtime::UseImageForTesting(0);
    }

    {
        PublishGameplayRoots(misplaced, tree);
        IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(reinterpret_cast<IMAGE_NT_HEADERS64*>(misplaced.base + 0x80));
        sections[1].Characteristics |= IMAGE_SCN_MEM_EXECUTE;
        runtime::UseImageForTesting(misplaced.Base());
        Check(PumpUntil([] { return StatusText().find("global outside a writable data section") != std::string::npos; }),
              "globals in an executable section are rejected before any is read");
        Check(runtime::SupportedMask() == 0 && BoolOf(tree.invincible) == 0, "a misplaced layout offers and writes nothing");
        runtime::UseImageForTesting(0);
    }

    {
        const cheats::ImageBytes& hash = cheats::kImageChecks[9];
        const uintptr_t page = (late.Base() + hash.rva) & ~uintptr_t{0xfff};
        VirtualFree(reinterpret_cast<void*>(page), 0x1000, MEM_DECOMMIT);
        runtime::UseImageForTesting(late.Base());
        Check(PumpUntil([] { return StatusText().find("signature unreadable") != std::string::npos; }),
              "a signature page that is not mapped yet is reported");
        late.Commit(hash.rva, hash.bytes.size());
        std::memcpy(late.base + hash.rva, hash.bytes.data(), hash.bytes.size());
        Check(PumpUntil([] { return Is(cheats::Availability::TreeNotReady); }),
              "an unreadable page is retried instead of rejecting the image for the session");
        runtime::UseImageForTesting(0);
    }

    {
        _putenv_s("ASTROHYBRID_GAME_VERSION", "01.007.000");
        runtime::UseImageForTesting(intel.Base());
        Check(PumpUntil([] { return Is(cheats::Availability::UnsupportedBuild); }), "another game version is unsupported");
        Check(StatusText().find("PPSA21567 01.007.000") != std::string::npos, "the menu names the unsupported build");
        _putenv_s("ASTROHYBRID_GAME_VERSION", "01.019.000");
        Check(PumpUntil([] { return Is(cheats::Availability::TreeNotReady); }),
              "the Intel-converted layout is verified like the AMD one");
        Check(StatusText().starts_with("Parameter tree not ready"), "the menu says the tree is not ready yet");
        runtime::UseImageForTesting(0);
    }
}

} // namespace

int main() {
    _putenv_s("ASTROHYBRID_CHEAT_JUMP_HEIGHT", "2");
    _putenv_s("ASTROHYBRID_CHEAT_INFINITE_GLIDE", "1");
    _putenv_s("ASTROHYBRID_CHEAT_INFINITE_HEALTH", "1");
    _putenv_s("ASTROHYBRID_CHEAT_MOVEMENT_SPEED", "2");
    _putenv_s("ASTROHYBRID_CHEAT_COIN_MULTIPLIER", "10");
    _putenv_s("ASTROHYBRID_GAME_TITLE_ID", "PPSA21567");
    _putenv_s("ASTROHYBRID_GAME_VERSION", "01.019.000");

    FakeImage image;
    RealMemory heap(0x4000);
    const fake_game::TreeAddresses tree = fake_game::BuildGameTree(heap, heap.Base(), heap.End());

    // GameManager -> CoinCounter, which holds the balance and the pending coins.
    alignas(8) uint8_t manager[0x200] = {};
    alignas(8) int32_t counter[2] = {46, 0};
    const uintptr_t counter_address = reinterpret_cast<uintptr_t>(counter);
    std::memcpy(manager + 0x128, &counter_address, sizeof(counter_address));
    image.SetGlobal(cheats::kGameManagerRva, reinterpret_cast<uintptr_t>(manager));

    runtime::Initialize();
    TestUnavailability(tree);
    runtime::UseImageForTesting(image.Base());

    // Title screen: the game has built no gameplay block yet; only the coin counter exists.
    PumpUntil([] { return runtime::SupportedMask() != 0; });
    Check(runtime::SupportedMask() == cheats::Bit(Cheat::CoinMultiplier), "before a level only the coin multiplier is available");
    Check(!runtime::Usable(Cheat::JumpHeight) && !runtime::Usable(Cheat::MovementSpeed) &&
              !runtime::Usable(Cheat::InfiniteGlide) && !runtime::Usable(Cheat::InfiniteHealth),
          "the gameplay cheats wait for their blocks");
    Check(runtime::MenuValue(Cheat::JumpHeight) == 0, "an unavailable cheat reads Off even though the launcher chose 2x");
    Check(runtime::CoinCounterFound(), "the coin counter is found");
    Check(Is(cheats::Availability::Partial), "the title screen is partly available");

    // The level loads: Hero and Hover are published first; Move/Speed/Jump also resolve via Hero.
    image.SetGlobal(cheats::kHeroRva, tree.hero);
    image.SetGlobal(cheats::kHoverRva, tree.hover);
    Pump(4);
    Check(runtime::SupportedMask() == (uint32_t{1} << cheats::kCheatCount) - 1u,
          "all five cheats resolve from Hero and Hover even before lazy Speed/Jump globals are cached");

    // A Move global that holds another group is rejected by its hash; the Hero child is used instead.
    image.SetGlobal(cheats::kHeroMoveRva, tree.hover);
    Pump(4);
    Check(runtime::Usable(Cheat::MovementSpeed) && Near(FloatOf(tree.speed_base), 16.0f),
          "a wrong-named Move root falls back to Hero.Move");
    Check(Near(FloatOf(tree.duration), 3600.0f), "the rejected root is never written as Move");

    // Publish the dedicated Hero Move, Speed and Jump globals as well.
    image.SetGlobal(cheats::kHeroMoveRva, tree.move);
    image.SetGlobal(cheats::kHeroSpeedRva, tree.speed);
    image.SetGlobal(cheats::kHeroJumpRva, tree.jump);
    Pump(4);
    Check(runtime::SupportedMask() == (uint32_t{1} << cheats::kCheatCount) - 1u, "all five cheats are available once the blocks exist");
    Check(Is(cheats::Availability::Ready) && StatusText().empty(), "a ready runtime shows no status line");

    // The launcher's values apply at once: 2x speed, 2x jump height, glide, invincibility.
    Check(Near(FloatOf(tree.speed_base), 16.0f), "Movement Speed 2x doubles BaseSpeed");
    Check(Near(FloatOf(tree.speed_max), 20.0f), "Movement Speed 2x doubles MaxSpeed");
    Check(Near(FloatOf(tree.jump_min), 3.0f), "Jump Height 2x doubles HeightMin");
    Check(Near(FloatOf(tree.jump_max), 6.0f), "Jump Height 2x doubles HeightMax");
    Check(Near(FloatOf(tree.jump_max_speed_y), 14.0f * std::sqrt(2.0f)), "Jump Height 2x scales MaxSpeedY by sqrt(2)");
    Check(Near(FloatOf(tree.duration), 3600.0f), "Infinite Glide raises MaxDuration");
    Check(BoolOf(tree.continuous) == 1, "Infinite Glide sets Continuous");
    Check(BoolOf(tree.invincible) == 1, "Invincibility sets Invincible");
    Pump(12);
    Check(Near(FloatOf(tree.speed_base), 16.0f) && Near(FloatOf(tree.speed_max), 20.0f) &&
              Near(FloatOf(tree.jump_min), 3.0f) && Near(FloatOf(tree.jump_max), 6.0f) &&
              Near(FloatOf(tree.jump_max_speed_y), 14.0f * std::sqrt(2.0f)),
          "repeated ticks never multiply again");

    // Each multiplier step applies to the original value; Off restores it exactly.
    for (const auto& [value, scale] : {std::pair{15, 1.5f}, std::pair{20, 2.0f}, std::pair{30, 3.0f}, std::pair{40, 4.0f}, std::pair{60, 6.0f}, std::pair{100, 10.0f}}) {
        while (runtime::MenuValue(Cheat::JumpHeight) != value) runtime::Change(Cheat::JumpHeight, 0);
        const float speed_scale = value <= 40 ? scale : 4.0f;
        if (value <= 40) while (runtime::MenuValue(Cheat::MovementSpeed) != value) runtime::Change(Cheat::MovementSpeed, 0);
        Pump(3);
        Check(Near(FloatOf(tree.jump_min), 1.5f * scale) && Near(FloatOf(tree.jump_max), 3.0f * scale) &&
                  Near(FloatOf(tree.jump_max_speed_y), 14.0f * std::sqrt(scale)),
              "Jump Height scales the heights by the step and MaxSpeedY by its square root");
        Check(Near(FloatOf(tree.speed_base), 8.0f * speed_scale) && Near(FloatOf(tree.speed_max), 10.0f * speed_scale),
              "Movement Speed scales BaseSpeed and MaxSpeed by the step");
        Check(Near(FloatOf(tree.duration), 3600.0f) && BoolOf(tree.invincible) == 1,
              "Jump and speed steps leave glide and invincibility alone");
    }
    while (runtime::MenuValue(Cheat::JumpHeight) != 0) runtime::Change(Cheat::JumpHeight, 0);
    while (runtime::MenuValue(Cheat::MovementSpeed) != 0) runtime::Change(Cheat::MovementSpeed, 0);
    Pump(3);
    Check(Near(FloatOf(tree.jump_min), 1.5f) && Near(FloatOf(tree.jump_max), 3.0f) &&
              Near(FloatOf(tree.jump_max_speed_y), 14.0f) && Near(FloatOf(tree.speed_base), 8.0f) &&
              Near(FloatOf(tree.speed_max), 10.0f),
          "Off restores the original jump and speed values");
    runtime::Change(Cheat::JumpHeight, 0);
    runtime::Change(Cheat::MovementSpeed, 0);
    Pump(3);
    Check(Near(FloatOf(tree.jump_min), 1.5f * 1.5f) && Near(FloatOf(tree.speed_base), 8.0f * 1.5f),
          "the cycle starts again from the original values");
    runtime::ResetAll();
    Pump(2);
    while (runtime::MenuValue(Cheat::JumpHeight) != 20) runtime::Change(Cheat::JumpHeight, 0);
    while (runtime::MenuValue(Cheat::MovementSpeed) != 20) runtime::Change(Cheat::MovementSpeed, 0);
    while (runtime::MenuValue(Cheat::InfiniteGlide) != 1) runtime::Change(Cheat::InfiniteGlide, 0);
    while (runtime::MenuValue(Cheat::InfiniteHealth) != 1) runtime::Change(Cheat::InfiniteHealth, 0);
    Pump(3);

    // F10 changes are session-only and take effect on the next tick.
    runtime::Change(Cheat::JumpHeight, 1);
    Pump(2);
    Check(Near(FloatOf(tree.jump_min), 4.5f) && Near(FloatOf(tree.jump_max), 9.0f) &&
              Near(FloatOf(tree.jump_max_speed_y), 14.0f * std::sqrt(3.0f)),
          "an F10 change to 3x applies");
    runtime::ResetAll();
    Pump(2);
    Check(Near(FloatOf(tree.speed_base), 8.0f) && Near(FloatOf(tree.speed_max), 10.0f) &&
              Near(FloatOf(tree.jump_min), 1.5f) && Near(FloatOf(tree.jump_max), 3.0f) &&
              Near(FloatOf(tree.jump_max_speed_y), 14.0f),
          "ResetAll restores the floats");
    Check(Near(FloatOf(tree.duration), 1.5f) && BoolOf(tree.continuous) == 0 && BoolOf(tree.invincible) == 0,
          "ResetAll restores the glide and the bools");

    // The game writes a new baseline (a level reload); the next application scales that one.
    runtime::Change(Cheat::MovementSpeed, 1);
    Pump(2);
    Check(Near(FloatOf(tree.speed_base), 8.0f * 1.5f) && Near(FloatOf(tree.speed_max), 10.0f * 1.5f),
          "the first step is 1.5x");
    Write<float>(tree.speed_base + cheats::kParamValue, 10.0f);
    Pump(2);
    Check(Near(FloatOf(tree.speed_base), 15.0f), "a new baseline from the game is scaled, not overwritten");

    // The game reads a node through an override child: the write must land on that child.
    alignas(8) uint8_t overrides[0x200] = {};
    struct OverrideMemory {
        uint8_t* block;
        unsigned char* At(uintptr_t address) { return reinterpret_cast<unsigned char*>(address); }
    } override_memory{overrides};
    const uintptr_t group = reinterpret_cast<uintptr_t>(overrides);
    const uintptr_t child = group + 0x80;
    fake_game::MakeGroup(override_memory, {group, 0x77777777u, cheats::ParamKind::Group}, child, child);
    fake_game::MakeFloat(override_memory, {child, cheats::kBaseSpeedHash, cheats::ParamKind::Float, group, 0}, 5.0f);
    Write<uint64_t>(tree.speed + cheats::kParamOverrideGroup, group);
    Write<float>(tree.speed_base + cheats::kParamValue, 8.0f);
    runtime::Change(Cheat::MovementSpeed, 1);
    Pump(3);
    Check(Near(FloatOf(child), 5.0f * 2.0f), "the override child the game reads is the one scaled");
    Check(Near(FloatOf(tree.speed_base), 8.0f), "the shadowed node is left alone");
    runtime::ResetAll();
    Pump(2);
    Check(Near(FloatOf(child), 5.0f), "the override child is restored");
    Write<uint64_t>(tree.speed + cheats::kParamOverrideGroup, 0);

    // Coins: only a pickup is multiplied.
    for (int step = 0; step < 3; ++step) runtime::Change(Cheat::CoinMultiplier, 1);
    Pump(2);
    const int32_t total_before = Read<int32_t>(counter_address);
    Write<int32_t>(counter_address + 4, 1);
    Pump(2);
    Check(Read<int32_t>(counter_address + 4) == 10 && Read<int32_t>(counter_address) == total_before,
          "a one-coin pickup at 10x leaves ten pending coins and the balance alone");
    Write<int32_t>(counter_address + 4, 15);
    Pump(2);
    Check(Read<int32_t>(counter_address + 4) == 60, "a five-coin pickup adds forty-five");
    Write<int32_t>(counter_address, 2000);
    Write<int32_t>(counter_address + 4, 0);
    Pump(2);
    Check(Read<int32_t>(counter_address) == 2000 && Read<int32_t>(counter_address + 4) == 0, "a loaded save is left alone");
    Write<int32_t>(counter_address + 4, 4);
    Pump(2);
    const int32_t pending = Read<int32_t>(counter_address + 4);
    Check(pending == 40, "a four-coin pickup adds thirty-six");
    Write<int32_t>(counter_address, 2000 + pending);
    Write<int32_t>(counter_address + 4, 0);
    Pump(2);
    Check(Read<int32_t>(counter_address) == 2040 && Read<int32_t>(counter_address + 4) == 0, "banking pending coins is not a pickup");
    Write<int32_t>(counter_address + 4, 700);
    Pump(2);
    Check(Read<int32_t>(counter_address + 4) == 700, "a restored pending count is not a pickup");
    Write<int32_t>(counter_address + 4, 0);
    Pump(2);
    // The level unloads: Hero disappears and nothing is written to it any more.
    runtime::Change(Cheat::MovementSpeed, 0);
    Pump(2);
    image.SetGlobal(cheats::kHeroRva, 0);
    image.SetGlobal(cheats::kHeroMoveRva, 0);
    image.SetGlobal(cheats::kHeroSpeedRva, 0);
    image.SetGlobal(cheats::kHeroJumpRva, 0);
    Write<float>(tree.jump_min + cheats::kParamValue, 123.0f);
    Pump(4);
    Check(!runtime::Usable(Cheat::JumpHeight) && !runtime::Usable(Cheat::MovementSpeed) &&
              !runtime::Usable(Cheat::InfiniteHealth),
          "the Hero cheats become unavailable");
    Check(runtime::Usable(Cheat::InfiniteGlide), "the Hover cheat stays available");
    Check(Near(FloatOf(tree.jump_min), 123.0f), "a block that is gone is never written");
    image.SetGlobal(cheats::kHeroRva, tree.hero);
    image.SetGlobal(cheats::kHeroMoveRva, tree.move);
    image.SetGlobal(cheats::kHeroSpeedRva, tree.speed);
    image.SetGlobal(cheats::kHeroJumpRva, tree.jump);
    Pump(3);
    Check(runtime::Usable(Cheat::JumpHeight) && runtime::Usable(Cheat::MovementSpeed),
          "blocks that come back are resolved again");

    // Shutdown restores on the next tick.
    runtime::Shutdown();
    Pump(2);
    Check(runtime::Stopped(), "shutdown stops the runtime");
    Check(Near(FloatOf(tree.duration), 1.5f) && BoolOf(tree.invincible) == 0, "shutdown restored the values");
    Pump(2);
    Check(runtime::SupportedMask() == 0, "a stopped runtime stays Off");
    Check(Is(cheats::Availability::Stopped), "a stopped runtime says so");

    runtime::UseImageForTesting(0);
    if (g_failures != 0) {
        std::printf("%d runtime test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("Runtime tests passed\n");
    return 0;
}
