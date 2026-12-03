#include "AutoOtaModel.hpp"
#include "BacklightPolicy.hpp"
#include "ButtonDebouncer.hpp"
#include "ButtonGesture.hpp"
#include "ChannelState.hpp"
#include "DebugBuffer.hpp"
#include "DebugDiscovery.hpp"
#include "DeviceIdentity.hpp"
#include "DutyTransition.hpp"
#include "HardwareDiagnostics.hpp"
#include "Ina228Scaling.hpp"
#include "IrRemoteMapper.hpp"
#include "LcdAlerts.hpp"
#include "LcdDashboard.hpp"
#include "LocalConfigRecord.hpp"
#include "LocalControlDiscovery.hpp"
#include "LocalOtaValidation.hpp"
#include "MqttCommandParser.hpp"
#include "MqttDiscoveryPayload.hpp"
#include "MqttPublishTracker.hpp"
#include "MqttSyncMachine.hpp"
#include "NecDecoder.hpp"
#include "OtaRequestValidator.hpp"
#include "PersistentSettings.hpp"
#include "PirAutomation.hpp"
#include "SecureSettingsRecord.hpp"
#include "StackModel.hpp"
#include "StatusIndicator.hpp"
#include "TemperatureModel.hpp"
#include "TerminalUi.hpp"
#include "WebLogBuffer.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {
unsigned failure_count = 0;

void expect(const bool condition, const char* const expression, const int line) noexcept {
    if (condition) {
        return;
    }

    std::printf("FAIL line %d: %s\n", line, expression);
    ++failure_count;
}

#define EXPECT_TRUE(expression) expect((expression), #expression, __LINE__)
#define EXPECT_EQ(expected, actual)                                                                \
    expect(((expected) == (actual)), #expected " == " #actual, __LINE__)

void expectLine(const LcdDashboard::Line& actual, const char* const expected,
                const int line) noexcept {
    bool equal = true;
    for (std::size_t index = 0; index < LcdDashboard::kColumnCount; ++index) {
        const char expected_character = (expected[index] == '\0') ? ' ' : expected[index];
        if (actual[index] != expected_character) {
            equal = false;
            break;
        }
        if (expected[index] == '\0') {
            for (std::size_t padding = index + 1U; padding < LcdDashboard::kColumnCount;
                 ++padding) {
                if (actual[padding] != ' ') {
                    equal = false;
                    break;
                }
            }
            break;
        }
    }
    expect(equal, expected, line);
}

#define EXPECT_LINE(expected, actual) expectLine((actual), (expected), __LINE__)

void testTerminalUi() noexcept {
    EXPECT_TRUE(terminal_ui::logColor(nullptr) == nullptr);
    EXPECT_TRUE(terminal_ui::logColor("") == nullptr);
    EXPECT_TRUE(terminal_ui::logColor("plain log") == nullptr);
    EXPECT_TRUE(std::strcmp(terminal_ui::logColor("E (123) test"), "\x1b[91m") == 0);
    EXPECT_TRUE(std::strcmp(terminal_ui::logColor("W (123) test"), "\x1b[93m") == 0);
    EXPECT_TRUE(std::strcmp(terminal_ui::logColor("I (123) test"), "\x1b[92m") == 0);
    EXPECT_TRUE(terminal_ui::lineHash("LED ON") == terminal_ui::lineHash("LED ON"));
    EXPECT_TRUE(terminal_ui::lineHash("LED ON") != terminal_ui::lineHash("LED OFF"));
}

std::uint64_t makeDs18b20Rom(const std::uint8_t serial_seed) noexcept {
    std::array<std::uint8_t, temperature_model::kRomSize> bytes{{
        temperature_model::kDs18b20FamilyCode,
        serial_seed,
        static_cast<std::uint8_t>(serial_seed + 1U),
        static_cast<std::uint8_t>(serial_seed + 2U),
        static_cast<std::uint8_t>(serial_seed + 3U),
        static_cast<std::uint8_t>(serial_seed + 4U),
        static_cast<std::uint8_t>(serial_seed + 5U),
        0U,
    }};
    bytes.back() = temperature_model::dallasCrc8(bytes.data(), bytes.size() - 1U);
    std::uint64_t rom_id = 0U;
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        rom_id |= static_cast<std::uint64_t>(bytes[index]) << (index * 8U);
    }
    return rom_id;
}

struct NecPulseSequence final {
    std::array<nec_remote::Pulse, 67> pulses{};
    std::size_t count{0};
};

void appendPulse(NecPulseSequence& sequence, const std::uint32_t duration_us,
                 const bool level_high) noexcept {
    sequence.pulses[sequence.count++] = nec_remote::Pulse{duration_us, level_high};
}

NecPulseSequence makeNecCommand(const std::uint8_t address_first, const std::uint8_t address_second,
                                const std::uint8_t command,
                                const std::uint8_t command_inverse) noexcept {
    NecPulseSequence sequence{};
    appendPulse(sequence, 9'000, false);
    appendPulse(sequence, 4'500, true);

    const std::array<std::uint8_t, 4> bytes{
        {address_first, address_second, command, command_inverse}};
    for (const std::uint8_t byte : bytes) {
        for (std::uint8_t bit = 0; bit < 8U; ++bit) {
            appendPulse(sequence, 560, false);
            appendPulse(sequence, ((byte & (1U << bit)) != 0U) ? 1'690U : 560U, true);
        }
    }
    appendPulse(sequence, 560, false);
    return sequence;
}

nec_remote::Frame makeRemoteFrame(const IrRemoteMapper::Command command) noexcept {
    return nec_remote::Frame{nec_remote::FrameType::command, IrRemoteMapper::kAddressFirst,
                             IrRemoteMapper::kAddressSecond, static_cast<std::uint8_t>(command),
                             static_cast<std::uint8_t>(~static_cast<std::uint8_t>(command))};
}

void testNecDecoderCommand() noexcept {
    const NecPulseSequence sequence = makeNecCommand(0x87, 0x5A, 0x45, 0xBA);
    const nec_remote::Frame frame = nec_remote::decode(sequence.pulses.data(), sequence.count);

    EXPECT_EQ(nec_remote::FrameType::command, frame.type);
    EXPECT_EQ(0x87U, frame.address_first);
    EXPECT_EQ(0x5AU, frame.address_second);
    EXPECT_EQ(0x45U, frame.command);
    EXPECT_EQ(0xBAU, frame.command_inverse);
}

void testNecDecoderRepeatAndInvalidTiming() noexcept {
    const std::array<nec_remote::Pulse, 3> repeat{{
        {9'000, false},
        {2'250, true},
        {560, false},
    }};
    EXPECT_EQ(nec_remote::FrameType::repeat, nec_remote::decode(repeat.data(), repeat.size()).type);

    NecPulseSequence malformed = makeNecCommand(0x87, 0x5A, 0x16, 0xE9);
    malformed.pulses[3].duration_us = 1'000;
    EXPECT_EQ(nec_remote::FrameType::invalid,
              nec_remote::decode(malformed.pulses.data(), malformed.count).type);
}

void testIrRemoteRoleSelection() noexcept {
    IrRemoteMapper mapper;
    nec_remote::Frame invalid = makeRemoteFrame(IrRemoteMapper::Command::power);
    invalid.address_first = 0x00;
    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(invalid, 10).type);
    invalid = makeRemoteFrame(IrRemoteMapper::Command::power);
    invalid.command_inverse = invalid.command;
    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(invalid, 20).type);

    EXPECT_EQ(IrRemoteAction::Type::none,
              mapper.process(makeRemoteFrame(IrRemoteMapper::Command::power), 100).type);

    IrRemoteAction action =
        mapper.process(makeRemoteFrame(IrRemoteMapper::Command::select_white_controller), 200);
    EXPECT_EQ(IrRemoteAction::Type::white_role_selected, action.type);
    EXPECT_EQ(IrRemoteMapper::Role::white_controller, mapper.activeRole());

    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::power), 300);
    EXPECT_EQ(IrRemoteAction::Type::selected_power, action.type);
    EXPECT_EQ(0U, action.target);

    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::select_rgb_controller), 400);
    EXPECT_EQ(IrRemoteAction::Type::rgb_role_selected, action.type);
    EXPECT_EQ(IrRemoteMapper::Role::rgb_controller, mapper.activeRole());
    EXPECT_EQ(IrRemoteAction::Type::none,
              mapper.process(makeRemoteFrame(IrRemoteMapper::Command::power), 500).type);
}

void testIrRemoteTargetAndTransitionSelection() noexcept {
    IrRemoteMapper mapper;
    static_cast<void>(
        mapper.process(makeRemoteFrame(IrRemoteMapper::Command::select_white_controller), 0));

    IrRemoteAction action =
        mapper.process(makeRemoteFrame(IrRemoteMapper::Command::target_previous), 100);
    EXPECT_EQ(IrRemoteAction::Type::target_changed, action.type);
    EXPECT_EQ(IrRemoteAction::kAllChannelsTarget, action.target);

    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::power), 150);
    EXPECT_EQ(IrRemoteAction::Type::power_target_required, action.type);
    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::rgb_toggle), 175);
    EXPECT_EQ(IrRemoteAction::Type::target_toggle, action.type);
    EXPECT_EQ(IrRemoteAction::kAllChannelsTarget, action.target);

    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::target_next), 200);
    EXPECT_EQ(0U, action.target);
    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::target_next), 225);
    EXPECT_EQ(1U, action.target);
    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::power), 250);
    EXPECT_EQ(IrRemoteAction::Type::selected_power, action.type);
    EXPECT_EQ(1U, action.target);
    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::target_next), 275);
    EXPECT_EQ(2U, action.target);
    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::power), 290);
    EXPECT_EQ(IrRemoteAction::Type::selected_power, action.type);
    EXPECT_EQ(2U, action.target);
    EXPECT_EQ(500U, mapper.transitionMs());

    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::cycle_transition), 300);
    EXPECT_EQ(IrRemoteAction::Type::transition_changed, action.type);
    EXPECT_EQ(2'000U, action.transition_ms);
    action = mapper.process(makeRemoteFrame(IrRemoteMapper::Command::cycle_transition), 400);
    EXPECT_EQ(0U, action.transition_ms);
}

void testIrRemoteRepeatPolicy() noexcept {
    IrRemoteMapper mapper;
    static_cast<void>(
        mapper.process(makeRemoteFrame(IrRemoteMapper::Command::select_white_controller), 0));

    IrRemoteAction action =
        mapper.process(makeRemoteFrame(IrRemoteMapper::Command::brightness_up), 1'000);
    EXPECT_EQ(IrRemoteAction::Type::brightness_up, action.type);
    EXPECT_TRUE(!action.repeated);

    const nec_remote::Frame repeat{nec_remote::FrameType::repeat, 0, 0, 0, 0};
    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(repeat, 1'110).type);
    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(repeat, 1'220).type);
    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(repeat, 1'330).type);
    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(repeat, 1'440).type);

    action = mapper.process(repeat, 1'550);
    EXPECT_EQ(IrRemoteAction::Type::brightness_up, action.type);
    EXPECT_TRUE(action.repeated);

    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(repeat, 1'900).type);
    static_cast<void>(mapper.process(makeRemoteFrame(IrRemoteMapper::Command::power), 2'000));
    EXPECT_EQ(IrRemoteAction::Type::none, mapper.process(repeat, 2'100).type);
}

void testSinglePressAndRelease() noexcept {
    ButtonDebouncer debouncer(25);
    debouncer.reset(false, 0);

    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 10));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 34));
    EXPECT_EQ(ButtonDebouncer::Event::pressed, debouncer.update(true, 35));
    EXPECT_TRUE(debouncer.isPressed());
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(false, 40));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(false, 64));
    EXPECT_EQ(ButtonDebouncer::Event::released, debouncer.update(false, 65));
    EXPECT_TRUE(!debouncer.isPressed());
}

void testBounceShorterThanThreshold() noexcept {
    ButtonDebouncer debouncer(25);
    debouncer.reset(false, 0);

    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 5));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(false, 10));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 15));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(false, 20));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 30));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 54));
    EXPECT_EQ(ButtonDebouncer::Event::pressed, debouncer.update(true, 55));
}

void testPirActiveHighContactDebounce() noexcept {
    ButtonDebouncer input(25);
    input.reset(false, 0); // LOW: zamkniety styk NC, stan normalny.

    EXPECT_EQ(ButtonDebouncer::Event::none, input.update(true, 10));
    EXPECT_EQ(ButtonDebouncer::Event::none, input.update(false, 15));
    EXPECT_EQ(ButtonDebouncer::Event::none, input.update(true, 20));
    EXPECT_EQ(ButtonDebouncer::Event::none, input.update(true, 44));
    EXPECT_EQ(ButtonDebouncer::Event::pressed, input.update(true, 45));
    EXPECT_TRUE(input.isPressed());

    EXPECT_EQ(ButtonDebouncer::Event::none, input.update(false, 50));
    EXPECT_EQ(ButtonDebouncer::Event::released, input.update(false, 75));
    EXPECT_TRUE(!input.isPressed());
}

void testHeldButtonAtStartup() noexcept {
    ButtonDebouncer debouncer(25);
    debouncer.reset(true, 100);

    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 200));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(false, 201));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(false, 225));
    EXPECT_EQ(ButtonDebouncer::Event::released, debouncer.update(false, 226));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 300));
    EXPECT_EQ(ButtonDebouncer::Event::pressed, debouncer.update(true, 325));
}

void testTimeCounterOverflow() noexcept {
    constexpr std::uint32_t maximum = std::numeric_limits<std::uint32_t>::max();
    ButtonDebouncer debouncer(25);
    debouncer.reset(false, maximum - 100U);

    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, maximum - 10U));
    EXPECT_EQ(ButtonDebouncer::Event::none, debouncer.update(true, 13));
    EXPECT_EQ(ButtonDebouncer::Event::pressed, debouncer.update(true, 14));
}

void testChannelToggle() noexcept {
    ChannelState state(100);

    EXPECT_TRUE(!state.isOn());
    EXPECT_EQ(100U, state.brightness());
    EXPECT_EQ(0U, state.targetDuty(4095));

    state.toggle();
    EXPECT_TRUE(state.isOn());
    EXPECT_EQ(4095U, state.targetDuty(4095));

    state.toggle();
    EXPECT_TRUE(!state.isOn());
    EXPECT_EQ(0U, state.targetDuty(4095));
}

void testBrightnessWhileOff() noexcept {
    ChannelState state(100);

    state.setBrightness(50);
    EXPECT_EQ(50U, state.brightness());
    EXPECT_EQ(0U, state.targetDuty(4095));

    state.turnOn();
    EXPECT_EQ(2048U, state.targetDuty(4095));

    state.turnOff();
    state.setBrightness(0);
    EXPECT_EQ(1U, state.brightness());
    state.turnOn();
    EXPECT_EQ(41U, state.targetDuty(4095));

    state.setBrightness(255);
    EXPECT_EQ(100U, state.brightness());
    EXPECT_EQ(4095U, state.targetDuty(4095));
}

void testShortPressGesture() noexcept {
    ButtonGesture gesture(500, 40);
    gesture.reset(false, 0);

    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 100));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 598));
    EXPECT_EQ(ButtonGesture::Event::short_press, gesture.update(false, 599));

    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 700));
    EXPECT_EQ(ButtonGesture::Event::short_press, gesture.update(false, 750));
}

void testLongPressGesture() noexcept {
    ButtonGesture gesture(500, 40);
    gesture.reset(false, 0);

    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 100));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 599));
    EXPECT_EQ(ButtonGesture::Event::long_press_started, gesture.update(true, 600));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 639));
    EXPECT_EQ(ButtonGesture::Event::long_press_step, gesture.update(true, 640));
    EXPECT_EQ(ButtonGesture::Event::long_press_step, gesture.update(true, 680));
    EXPECT_EQ(ButtonGesture::Event::long_press_ended, gesture.update(false, 700));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(false, 701));
}

void testGestureHeldAtStartup() noexcept {
    ButtonGesture gesture(500, 40);
    gesture.reset(true, 100);

    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 1'000));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(false, 1'001));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 1'100));
    EXPECT_EQ(ButtonGesture::Event::short_press, gesture.update(false, 1'200));
}

void testGestureTimeOverflow() noexcept {
    constexpr std::uint32_t maximum = std::numeric_limits<std::uint32_t>::max();
    ButtonGesture gesture(500, 40);
    gesture.reset(false, maximum - 300U);

    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, maximum - 200U));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 298));
    EXPECT_EQ(ButtonGesture::Event::long_press_started, gesture.update(true, 299));
    EXPECT_EQ(ButtonGesture::Event::long_press_step, gesture.update(true, 339));
}

void testDimmingFromOff() noexcept {
    ChannelState state(100);

    EXPECT_TRUE(state.beginDimming());
    EXPECT_TRUE(state.isOn());
    EXPECT_TRUE(state.isDimming());
    EXPECT_EQ(1U, state.brightness());
    EXPECT_EQ(ChannelState::DimmingDirection::brighter, state.dimmingDirection());

    EXPECT_TRUE(state.stepDimming());
    EXPECT_EQ(2U, state.brightness());
    state.endDimming();
    EXPECT_TRUE(!state.isDimming());
}

void testDimmingAlternatesAtLimits() noexcept {
    ChannelState state(100);
    state.turnOn();

    EXPECT_TRUE(state.beginDimming());
    EXPECT_EQ(ChannelState::DimmingDirection::dimmer, state.dimmingDirection());
    EXPECT_EQ(99U, state.brightness());

    for (unsigned step = 0; step < 98U; ++step) {
        EXPECT_TRUE(state.stepDimming());
    }
    EXPECT_EQ(1U, state.brightness());
    EXPECT_TRUE(!state.stepDimming());
    state.endDimming();

    EXPECT_TRUE(state.beginDimming());
    EXPECT_EQ(ChannelState::DimmingDirection::brighter, state.dimmingDirection());
    EXPECT_EQ(2U, state.brightness());
}

void testLinearDutyTransition() noexcept {
    DutyTransition transition;
    transition.reset(0, 100);

    EXPECT_TRUE(!transition.retarget(1'000, 100, 100));
    EXPECT_TRUE(transition.isActive());
    EXPECT_TRUE(transition.update(149));
    EXPECT_EQ(490U, transition.currentDuty());
    EXPECT_TRUE(transition.update(150));
    EXPECT_EQ(500U, transition.currentDuty());
    EXPECT_TRUE(transition.update(200));
    EXPECT_EQ(1'000U, transition.currentDuty());
    EXPECT_TRUE(!transition.isActive());
}

void testDutyTransitionRetarget() noexcept {
    DutyTransition transition;
    transition.reset(0, 0);

    EXPECT_TRUE(!transition.retarget(1'000, 100, 0));
    EXPECT_TRUE(transition.retarget(0, 50, 50));
    EXPECT_EQ(500U, transition.currentDuty());
    EXPECT_EQ(0U, transition.targetDuty());
    EXPECT_TRUE(transition.update(75));
    EXPECT_EQ(250U, transition.currentDuty());
    EXPECT_TRUE(transition.update(100));
    EXPECT_EQ(0U, transition.currentDuty());
}

void testDutyTransitionTimeOverflow() noexcept {
    constexpr std::uint32_t maximum = std::numeric_limits<std::uint32_t>::max();
    DutyTransition transition;
    transition.reset(0, maximum - 10U);

    EXPECT_TRUE(!transition.retarget(100, 20, maximum - 10U));
    EXPECT_TRUE(transition.update(maximum));
    EXPECT_EQ(50U, transition.currentDuty());
    EXPECT_TRUE(transition.update(9));
    EXPECT_EQ(100U, transition.currentDuty());
    EXPECT_TRUE(!transition.isActive());
}

void testStatusIndicatorHeartbeat() noexcept {
    StatusIndicator indicator(500);
    indicator.reset(false, 100);

    EXPECT_TRUE(indicator.isIlluminated());
    EXPECT_TRUE(!indicator.isFaultLatched());
    EXPECT_TRUE(!indicator.update(599));
    EXPECT_TRUE(indicator.update(600));
    EXPECT_TRUE(!indicator.isIlluminated());
    EXPECT_TRUE(!indicator.update(1'099));
    EXPECT_TRUE(indicator.update(1'100));
    EXPECT_TRUE(indicator.isIlluminated());
}

void testStatusIndicatorOta() noexcept {
    StatusIndicator indicator(500);
    indicator.reset(true, 0);
    indicator.setUpdating(true, 100);
    EXPECT_TRUE(!indicator.update(349));
    EXPECT_TRUE(indicator.update(350));
    EXPECT_TRUE(!indicator.isIlluminated());
    EXPECT_TRUE(indicator.isFaultLatched());
    indicator.setUpdating(false, 400);
    EXPECT_TRUE(indicator.isIlluminated());
    EXPECT_TRUE(!indicator.update(1000));
    indicator.clearFault(1000);
    indicator.setUpdating(true, 1000);
    EXPECT_TRUE(indicator.update(1250));
    indicator.setUpdating(false, 1300);
    EXPECT_TRUE(!indicator.update(1799));
    EXPECT_TRUE(indicator.update(1800));
}

void testStatusIndicatorFaultLifecycle() noexcept {
    StatusIndicator indicator(500);
    indicator.reset(false, 0);

    EXPECT_TRUE(indicator.update(500));
    EXPECT_TRUE(!indicator.isIlluminated());

    indicator.latchFault();
    EXPECT_TRUE(indicator.isFaultLatched());
    EXPECT_TRUE(indicator.isIlluminated());
    EXPECT_TRUE(!indicator.update(10'000));
    EXPECT_TRUE(indicator.isIlluminated());

    indicator.clearFault(10'000);
    EXPECT_TRUE(!indicator.isFaultLatched());
    EXPECT_TRUE(indicator.isIlluminated());
    EXPECT_TRUE(!indicator.update(10'499));
    EXPECT_TRUE(indicator.update(10'500));
    EXPECT_TRUE(!indicator.isIlluminated());
}

void testLcdDashboardLayout() noexcept {
    const std::array<LcdDashboard::ChannelSnapshot, LcdDashboard::kChannelCount> channels{{
        {false, 100},
        {true, 61},
        {true, 1},
        {false, 42},
        {true, 100},
    }};

    const LcdDashboard::NetworkSnapshot network{};
    const LcdDashboard::MqttSnapshot mqtt{};
    const LcdDashboard::Lines lines =
        LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                             LcdDashboard::InformationPage::status);
    EXPECT_LINE("1:OFF100%  2:ON  61%", lines[0]);
    EXPECT_LINE("3:ON   1%  4:OFF 42%", lines[1]);
    EXPECT_LINE("5:ON 100%", lines[2]);
    EXPECT_LINE("STATUS: BEZ ALARMOW", lines[3]);
}

void testLcdDashboardMeasurementField() noexcept {
    const std::array<LcdDashboard::ChannelSnapshot, LcdDashboard::kChannelCount> channels{{
        {false, 100},
        {false, 100},
        {false, 100},
        {false, 100},
        {true, 100},
    }};
    const LcdDashboard::NetworkSnapshot network{};
    const LcdDashboard::MqttSnapshot mqtt{};
    LcdDashboard::MeasurementSnapshot measurement{};
    measurement.current_supported = true;
    measurement.current_available = true;
    measurement.current_milliamps = 9'375;

    LcdDashboard::Lines lines = LcdDashboard::render(
        channels, LcdDashboard::Status::ok, 0, network, mqtt, LcdDashboard::InformationPage::status,
        LcdDashboard::NoticeSnapshot{}, measurement, LcdDashboard::MeasurementPage::current);
    EXPECT_LINE("5:ON 100% I: 9375mA", lines[2]);

    measurement.radiator_configured = true;
    measurement.radiator_temperature_available = true;
    measurement.radiator_temperature_millicelsius = 25'000;
    lines =
        LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                             LcdDashboard::InformationPage::status, LcdDashboard::NoticeSnapshot{},
                             measurement, LcdDashboard::MeasurementPage::radiator_temperature);
    EXPECT_LINE("5:ON 100% R: 25.0\xDF"
                "C",
                lines[2]);

    measurement.radiator_temperature_millicelsius = -500;
    lines =
        LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                             LcdDashboard::InformationPage::status, LcdDashboard::NoticeSnapshot{},
                             measurement, LcdDashboard::MeasurementPage::radiator_temperature);
    EXPECT_LINE("5:ON 100% R:-0.5\xDF"
                "C",
                lines[2]);

    measurement.enclosure_configured = true;
    lines =
        LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                             LcdDashboard::InformationPage::status, LcdDashboard::NoticeSnapshot{},
                             measurement, LcdDashboard::MeasurementPage::enclosure_temperature);
    EXPECT_LINE("5:ON 100% O: BRAK", lines[2]);
    EXPECT_EQ(
        LcdDashboard::MeasurementPage::enclosure_temperature,
        LcdDashboard::nextMeasurementPage(LcdDashboard::MeasurementPage::radiator_temperature));
    EXPECT_EQ(
        LcdDashboard::MeasurementPage::current,
        LcdDashboard::nextMeasurementPage(LcdDashboard::MeasurementPage::enclosure_temperature));
}

void testLcdDashboardMeasurementRotationSkipsUnusedPages() noexcept {
    LcdDashboard::MeasurementSnapshot measurement{};
    measurement.radiator_configured = true;
    measurement.current_supported = true;
    EXPECT_EQ(LcdDashboard::MeasurementPage::current,
              LcdDashboard::nextMeasurementPage(LcdDashboard::MeasurementPage::radiator_temperature,
                                                measurement));
    EXPECT_EQ(
        LcdDashboard::MeasurementPage::radiator_temperature,
        LcdDashboard::nextMeasurementPage(LcdDashboard::MeasurementPage::current, measurement));

    measurement.current_supported = false;
    EXPECT_EQ(LcdDashboard::MeasurementPage::radiator_temperature,
              LcdDashboard::nextMeasurementPage(LcdDashboard::MeasurementPage::radiator_temperature,
                                                measurement));
}

void testTemperatureModelCrcRomAndScratchpad() noexcept {
    const std::uint64_t rom_id = makeDs18b20Rom(0x10U);
    EXPECT_TRUE(temperature_model::romIsValid(rom_id));
    EXPECT_TRUE(!temperature_model::romIsValid(rom_id ^ (std::uint64_t{1} << 16U)));

    std::array<std::uint8_t, temperature_model::kScratchpadSize> scratchpad{{
        0x91U,
        0x01U,
        0x4BU,
        0x46U,
        0x7FU,
        0xFFU,
        0x0CU,
        0x10U,
        0U,
    }};
    scratchpad.back() = temperature_model::dallasCrc8(scratchpad.data(), scratchpad.size() - 1U);
    std::int32_t temperature = 0;
    EXPECT_TRUE(
        temperature_model::parseScratchpad(scratchpad.data(), scratchpad.size(), temperature));
    EXPECT_EQ(25'063, temperature);

    scratchpad[0] = 0x5EU;
    scratchpad[1] = 0xFFU;
    scratchpad.back() = temperature_model::dallasCrc8(scratchpad.data(), scratchpad.size() - 1U);
    EXPECT_TRUE(
        temperature_model::parseScratchpad(scratchpad.data(), scratchpad.size(), temperature));
    EXPECT_EQ(-10'125, temperature);
    scratchpad.back() ^= 0x01U;
    EXPECT_TRUE(
        !temperature_model::parseScratchpad(scratchpad.data(), scratchpad.size(), temperature));
}

void testIna228ScalingForTenMilliohmShunt() noexcept {
    EXPECT_EQ(3'277U, ina228_scaling::kNominalShuntCalibration);
    EXPECT_EQ(375'000, ina228_scaling::decodeSigned20(375'000U << 4U));
    EXPECT_EQ(-1, ina228_scaling::decodeSigned20(0x00FF'FFF0U));
    EXPECT_EQ(9'375, ina228_scaling::currentMilliamps(375'000));
    EXPECT_EQ(93'750, ina228_scaling::shuntMicrovolts(300'000));
    EXPECT_EQ(24'000U, ina228_scaling::busVoltageMillivolts(122'880));
    EXPECT_EQ(225'000U, ina228_scaling::powerMilliwatts(2'812'500));
    EXPECT_EQ(1'000U, ina228_scaling::energyMilliwattHours(2'812'500));
    EXPECT_EQ(25'000, ina228_scaling::dieTemperatureMillicelsius(3'200));
}

void testLcdDashboardStatus() noexcept {
    const std::array<LcdDashboard::ChannelSnapshot, LcdDashboard::kChannelCount> channels{};
    const LcdDashboard::NetworkSnapshot network{};
    const LcdDashboard::MqttSnapshot mqtt{};

    LcdDashboard::Lines lines =
        LcdDashboard::render(channels, LcdDashboard::Status::watchdog_reset, 90'061, network, mqtt,
                             LcdDashboard::InformationPage::uptime);
    EXPECT_LINE("RESET: WATCHDOG", lines[3]);

    lines = LcdDashboard::render(channels, LcdDashboard::Status::fault, 90'061, network, mqtt,
                                 LcdDashboard::InformationPage::uptime);
    EXPECT_LINE("LOKALNIE: BLAD", lines[3]);
    using Status = LcdDashboard::Status;
    EXPECT_EQ(Status::nvram_fault, LcdDashboard::withNvramFault(Status::ok, true));
    EXPECT_EQ(Status::ok, LcdDashboard::withNvramFault(Status::ok, false));
    EXPECT_EQ(Status::fault, LcdDashboard::withNvramFault(Status::fault, true));
    EXPECT_EQ(Status::watchdog_reset, LcdDashboard::withNvramFault(Status::watchdog_reset, true));
    LcdDashboard::NoticeSnapshot notice{};
    notice.active = true;
    std::memcpy(notice.text.data(), "NOTICE", sizeof("NOTICE"));
    lines = LcdDashboard::render(channels, Status::nvram_fault, 90'061, network, mqtt,
                                 LcdDashboard::InformationPage::uptime, notice);
    EXPECT_LINE("DS1307: BLAD NVRAM", lines[3]);
    lines = LcdDashboard::render(channels, LcdDashboard::withNvramFault(Status::ok, false), 90'061,
                                 network, mqtt, LcdDashboard::InformationPage::status);
    EXPECT_LINE("STATUS: BEZ ALARMOW", lines[3]);
}

void testLcdDashboardInformationRotation() noexcept {
    const std::array<LcdDashboard::ChannelSnapshot, LcdDashboard::kChannelCount> channels{};
    const LcdDashboard::NetworkSnapshot network{};
    const LcdDashboard::MqttSnapshot mqtt{};

    const LcdDashboard::Lines lines =
        LcdDashboard::render(channels, LcdDashboard::Status::ok, 90'061, network, mqtt,
                             LcdDashboard::InformationPage::uptime);
    EXPECT_LINE("UP 1d 01:01:01", lines[3]);
    EXPECT_EQ(LcdDashboard::InformationPage::uptime,
              LcdDashboard::nextInformationPage(LcdDashboard::InformationPage::status));
    EXPECT_EQ(LcdDashboard::InformationPage::wifi,
              LcdDashboard::nextInformationPage(LcdDashboard::InformationPage::uptime));
    EXPECT_EQ(LcdDashboard::InformationPage::ip,
              LcdDashboard::nextInformationPage(LcdDashboard::InformationPage::wifi));
    EXPECT_EQ(LcdDashboard::InformationPage::mqtt,
              LcdDashboard::nextInformationPage(LcdDashboard::InformationPage::ip));
    EXPECT_EQ(LcdDashboard::InformationPage::date_time,
              LcdDashboard::nextInformationPage(LcdDashboard::InformationPage::mqtt));
    EXPECT_EQ(LcdDashboard::InformationPage::status,
              LcdDashboard::nextInformationPage(LcdDashboard::InformationPage::date_time));
}

void testLcdDashboardNetworkPages() noexcept {
    const std::array<LcdDashboard::ChannelSnapshot, LcdDashboard::kChannelCount> channels{};
    LcdDashboard::NetworkSnapshot network{};
    const LcdDashboard::MqttSnapshot mqtt{};

    LcdDashboard::Lines lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network,
                                                     mqtt, LcdDashboard::InformationPage::wifi);
    EXPECT_LINE("WIFI: NIEDOSTEPNE", lines[3]);

    network.state = LcdDashboard::NetworkState::connected;
    network.rssi_dbm = -61;
    static_cast<void>(std::snprintf(network.ssid.data(), network.ssid.size(), "Dom_2G"));
    static_cast<void>(std::snprintf(network.ip.data(), network.ip.size(), "192.168.1.84"));
    static_cast<void>(std::snprintf(network.local_time.data(), network.local_time.size(),
                                    "27.07.2026 21:37:45 CEST"));
    network.time_synchronized = true;

    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::wifi);
    EXPECT_LINE("-61dBm Dom_2G", lines[3]);

    static_cast<void>(
        std::snprintf(network.ssid.data(), network.ssid.size(), "Bardzo-Dluga-Nazwa"));
    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::wifi);
    EXPECT_LINE("-61dBm Bardzo-Dluga-", lines[3]);

    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::ip);
    EXPECT_LINE("IP 192.168.1.84", lines[3]);
    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::date_time);
    EXPECT_LINE("27.07.2026 21:37:45", lines[3]);
}

void testLcdDashboardMqttPage() noexcept {
    const std::array<LcdDashboard::ChannelSnapshot, LcdDashboard::kChannelCount> channels{};
    const LcdDashboard::NetworkSnapshot network{};
    LcdDashboard::MqttSnapshot mqtt{};

    LcdDashboard::Lines lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network,
                                                     mqtt, LcdDashboard::InformationPage::mqtt);
    EXPECT_LINE("MQTT: NIEDOSTEPNE", lines[3]);

    mqtt.state = LcdDashboard::MqttState::unconfigured;
    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::mqtt);
    EXPECT_LINE("MQTT: BRAK KONFIG", lines[3]);

    mqtt.state = LcdDashboard::MqttState::connected;
    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::mqtt);
    EXPECT_LINE("MQTT: POLACZONE", lines[3]);

    mqtt.publish_backlog = true;
    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::mqtt);
    EXPECT_LINE("MQTT: KOLEJKA PELNA", lines[3]);
    mqtt.publish_backlog = false;

    mqtt.state = LcdDashboard::MqttState::authentication_error;
    lines = LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                                 LcdDashboard::InformationPage::mqtt);
    EXPECT_LINE("MQTT: BLAD LOGOWANIA", lines[3]);
}

void testLcdDashboardNoticeAndFaultPriority() noexcept {
    const std::array<LcdDashboard::ChannelSnapshot, LcdDashboard::kChannelCount> channels{};
    const LcdDashboard::NetworkSnapshot network{};
    const LcdDashboard::MqttSnapshot mqtt{};
    LcdDashboard::NoticeSnapshot notice{};
    notice.active = true;
    static_cast<void>(std::snprintf(notice.text.data(), notice.text.size(), "IR: KANAL 3"));

    LcdDashboard::Lines lines =
        LcdDashboard::render(channels, LcdDashboard::Status::ok, 0, network, mqtt,
                             LcdDashboard::InformationPage::wifi, notice);
    EXPECT_LINE("IR: KANAL 3", lines[3]);

    lines = LcdDashboard::render(channels, LcdDashboard::Status::fault, 0, network, mqtt,
                                 LcdDashboard::InformationPage::wifi, notice);
    EXPECT_LINE("LOKALNIE: BLAD", lines[3]);
}

void testDeviceIdentityUsesNeutralChannelNames() noexcept {
    EXPECT_TRUE(std::strcmp(device_identity::kDisplayName, "Sterownik LED") == 0);
    EXPECT_TRUE(std::strcmp(device_identity::kManufacturer, "Daniel Parzniewski") == 0);
    EXPECT_TRUE(std::strcmp(device_identity::kModel, "ESP32 5-channel PWM") == 0);
    EXPECT_TRUE(std::strcmp(device_identity::kTechnicalSlug, "sterownik-led") == 0);
    EXPECT_TRUE(std::strcmp(device_identity::kDeviceIdPrefix, "sterownik_led") == 0);

    constexpr std::array<const char*, 5> expected_names{{
        "Kanał 1",
        "Kanał 2",
        "Kanał 3",
        "Kanał 4",
        "Kanał 5",
    }};
    for (std::size_t index = 0; index < expected_names.size(); ++index) {
        EXPECT_TRUE(std::strcmp(device_identity::kHomeAssistantChannelNames[index],
                                expected_names[index]) == 0);
    }

    constexpr std::array<const char*, 2> expected_pir_names{{
        "Wejście PIR 1",
        "Wejście PIR 2",
    }};
    for (std::size_t index = 0; index < expected_pir_names.size(); ++index) {
        EXPECT_TRUE(std::strcmp(device_identity::kHomeAssistantPirInputNames[index],
                                expected_pir_names[index]) == 0);
    }
}

void testMqttCommandParser() noexcept {
    ControlCommand command{};
    constexpr char payload[] = R"({"state":"ON","brightness":128,"transition":1.25})";
    EXPECT_EQ(mqtt_protocol::ParseResult::ok,
              mqtt_protocol::parseCommand(payload, sizeof(payload) - 1U, command));
    EXPECT_EQ(ControlCommand::StateAction::turn_on, command.state);
    EXPECT_TRUE(command.brightness_present);
    EXPECT_EQ(128U, command.brightness);
    EXPECT_TRUE(command.transition_present);
    EXPECT_EQ(1'250U, command.transition_ms);

    constexpr char brightness_only[] = R"({"brightness":0})";
    EXPECT_EQ(mqtt_protocol::ParseResult::ok,
              mqtt_protocol::parseCommand(brightness_only, sizeof(brightness_only) - 1U, command));
    EXPECT_EQ(ControlCommand::StateAction::unchanged, command.state);
    EXPECT_TRUE(command.brightness_present);
    EXPECT_EQ(0U, command.brightness);
    EXPECT_TRUE(!command.transition_present);

    EXPECT_EQ(1U, mqtt_protocol::brightnessToPercent(0));
    EXPECT_EQ(1U, mqtt_protocol::brightnessToPercent(1));
    EXPECT_EQ(50U, mqtt_protocol::brightnessToPercent(128));
    EXPECT_EQ(100U, mqtt_protocol::brightnessToPercent(255));
    EXPECT_EQ(3U, mqtt_protocol::percentToBrightness(1));
    EXPECT_EQ(128U, mqtt_protocol::percentToBrightness(50));
    EXPECT_EQ(255U, mqtt_protocol::percentToBrightness(100));
}

void testMqttCommandParserRejectsInvalidPayloads() noexcept {
    ControlCommand command{};
    constexpr char fractional_brightness[] = R"({"brightness":10.5})";
    EXPECT_EQ(mqtt_protocol::ParseResult::invalid_brightness,
              mqtt_protocol::parseCommand(fractional_brightness, sizeof(fractional_brightness) - 1U,
                                          command));

    constexpr char excessive_brightness[] = R"({"brightness":256})";
    EXPECT_EQ(mqtt_protocol::ParseResult::invalid_brightness,
              mqtt_protocol::parseCommand(excessive_brightness, sizeof(excessive_brightness) - 1U,
                                          command));

    constexpr char bad_state[] = R"({"state":"on"})";
    EXPECT_EQ(mqtt_protocol::ParseResult::invalid_state,
              mqtt_protocol::parseCommand(bad_state, sizeof(bad_state) - 1U, command));

    constexpr char transition_only[] = R"({"transition":2})";
    EXPECT_EQ(mqtt_protocol::ParseResult::no_action,
              mqtt_protocol::parseCommand(transition_only, sizeof(transition_only) - 1U, command));

    constexpr char unknown_field[] = R"({"state":"OFF","effect":"blink"})";
    EXPECT_EQ(mqtt_protocol::ParseResult::unsupported_field,
              mqtt_protocol::parseCommand(unknown_field, sizeof(unknown_field) - 1U, command));

    constexpr char duplicate_field[] = R"({"state":"ON","state":"OFF"})";
    EXPECT_EQ(mqtt_protocol::ParseResult::duplicate_field,
              mqtt_protocol::parseCommand(duplicate_field, sizeof(duplicate_field) - 1U, command));

    constexpr char trailing_text[] = R"({"state":"ON"}x)";
    EXPECT_EQ(mqtt_protocol::ParseResult::invalid_json,
              mqtt_protocol::parseCommand(trailing_text, sizeof(trailing_text) - 1U, command));

    constexpr char root_array[] = R"([{"state":"ON"}])";
    EXPECT_EQ(mqtt_protocol::ParseResult::root_not_object,
              mqtt_protocol::parseCommand(root_array, sizeof(root_array) - 1U, command));

    constexpr char empty_object[] = R"({})";
    EXPECT_EQ(mqtt_protocol::ParseResult::no_action,
              mqtt_protocol::parseCommand(empty_object, sizeof(empty_object) - 1U, command));

    constexpr char excessive_transition[] = R"({"state":"ON","transition":3600.001})";
    EXPECT_EQ(mqtt_protocol::ParseResult::invalid_transition,
              mqtt_protocol::parseCommand(excessive_transition, sizeof(excessive_transition) - 1U,
                                          command));

    std::array<char, mqtt_protocol::kMaxCommandPayloadLength + 1U> oversized_payload{};
    oversized_payload.fill('x');
    EXPECT_EQ(
        mqtt_protocol::ParseResult::payload_too_long,
        mqtt_protocol::parseCommand(oversized_payload.data(), oversized_payload.size(), command));
}

void testMqttPublishTrackerRetriesOnlyUnpublishedFields() noexcept {
    MqttPublishTracker tracker;
    const auto channel = MqttPublishTracker::Field::channel_1;
    const auto temperature = MqttPublishTracker::Field::enclosure_temperature;

    EXPECT_TRUE(tracker.needsPublish(channel, 100U));
    tracker.markPublished(channel, 100U);
    EXPECT_TRUE(!tracker.needsPublish(channel, 100U));
    EXPECT_TRUE(tracker.needsPublish(channel, 101U));
    EXPECT_TRUE(tracker.needsPublish(temperature, 26'625U));

    tracker.markPublished(temperature, 26'625U);
    tracker.invalidate(temperature);
    EXPECT_TRUE(tracker.needsPublish(temperature, 26'625U));

    tracker.markPublished(channel, 101U);
    tracker.markPublished(temperature, 26'625U);
    tracker.invalidateAll();
    EXPECT_TRUE(tracker.needsPublish(channel, 101U));
    EXPECT_TRUE(tracker.needsPublish(temperature, 26'625U));
}

void testOtaRequestValidation() noexcept {
    using ota_request::ValidationResult;

    constexpr char public_url[] = "https://firmware.example.org/sterownik-led.bin";
    EXPECT_EQ(ValidationResult::ok, ota_request::validate(public_url, sizeof(public_url) - 1U));

    constexpr char local_url[] = "https://192.168.1.40:8443/fw.bin?build=8";
    EXPECT_EQ(ValidationResult::ok, ota_request::validate(local_url, sizeof(local_url) - 1U));

    constexpr char path_with_at[] = "https://example.org/builds/fw@next.bin";
    EXPECT_EQ(ValidationResult::ok, ota_request::validate(path_with_at, sizeof(path_with_at) - 1U));

    constexpr char insecure_url[] = "http://example.org/fw.bin";
    EXPECT_EQ(ValidationResult::insecure_scheme,
              ota_request::validate(insecure_url, sizeof(insecure_url) - 1U));
    EXPECT_EQ(ValidationResult::empty, ota_request::validate(nullptr, 0U));

    constexpr char missing_host[] = "https:///fw.bin";
    EXPECT_EQ(ValidationResult::missing_host,
              ota_request::validate(missing_host, sizeof(missing_host) - 1U));

    constexpr char credentials[] = "https://user@example.org/fw.bin";
    EXPECT_EQ(ValidationResult::credentials_not_allowed,
              ota_request::validate(credentials, sizeof(credentials) - 1U));

    constexpr char whitespace[] = "https://example.org/fw bad.bin";
    EXPECT_EQ(ValidationResult::invalid_character,
              ota_request::validate(whitespace, sizeof(whitespace) - 1U));

    constexpr char fragment[] = "https://example.org/fw.bin#old";
    EXPECT_EQ(ValidationResult::invalid_character,
              ota_request::validate(fragment, sizeof(fragment) - 1U));
    EXPECT_EQ(ValidationResult::too_long,
              ota_request::validate(public_url, ota_request::kMaxUrlLength + 1U));
}

void testSecureSettingsRecordLayout() noexcept {
    SecureSettingsRecord::Slot slot{};
    SecureSettingsRecord::Nonce nonce{};
    for (std::size_t index = 0; index < nonce.size(); ++index) {
        nonce[index] = static_cast<std::uint8_t>(index + 1U);
    }

    EXPECT_TRUE(SecureSettingsRecord::prepareStaged(slot, 7, 3, 123, nonce));

    SecureSettingsRecord::Metadata metadata{};
    EXPECT_TRUE(SecureSettingsRecord::inspect(slot, false, metadata));
    EXPECT_TRUE(!SecureSettingsRecord::inspect(slot, true, metadata));

    SecureSettingsRecord::markCommitted(slot);
    EXPECT_TRUE(SecureSettingsRecord::inspect(slot, true, metadata));
    EXPECT_EQ(7U, metadata.sequence);
    EXPECT_EQ(3U, metadata.key_generation);
    EXPECT_EQ(123U, metadata.payload_size);
    EXPECT_EQ(nonce[0], metadata.nonce[0]);
    EXPECT_EQ(nonce[11], metadata.nonce[11]);
    EXPECT_EQ(31U, SecureSettingsRecord::aadSize());
}

void testSecureSettingsRecordRejectsInvalidData() noexcept {
    SecureSettingsRecord::Slot slot{};
    slot.fill(0xFF);
    SecureSettingsRecord::Metadata metadata{};
    EXPECT_TRUE(!SecureSettingsRecord::inspect(slot, false, metadata));

    SecureSettingsRecord::Nonce nonce{};
    EXPECT_TRUE(!SecureSettingsRecord::prepareStaged(
        slot, 1, 1, SecureSettingsRecord::kMaxPayloadSize + 1U, nonce));

    EXPECT_TRUE(SecureSettingsRecord::prepareStaged(slot, 1, 1,
                                                    SecureSettingsRecord::kMaxPayloadSize, nonce));
    SecureSettingsRecord::markCommitted(slot);
    slot[1] = static_cast<std::uint8_t>(slot[1] ^ 0x01U);
    EXPECT_TRUE(!SecureSettingsRecord::inspect(slot, true, metadata));
}

void testSecureSettingsSequenceOrdering() noexcept {
    constexpr std::uint32_t maximum = std::numeric_limits<std::uint32_t>::max();
    EXPECT_TRUE(SecureSettingsRecord::sequenceIsNewer(2, 1));
    EXPECT_TRUE(!SecureSettingsRecord::sequenceIsNewer(1, 2));
    EXPECT_TRUE(!SecureSettingsRecord::sequenceIsNewer(5, 5));
    EXPECT_TRUE(SecureSettingsRecord::sequenceIsNewer(0, maximum));

    EXPECT_EQ(SecureSettingsRecord::SlotSelection::none,
              SecureSettingsRecord::chooseNewest(false, 0, false, 0));
    EXPECT_EQ(SecureSettingsRecord::SlotSelection::first,
              SecureSettingsRecord::chooseNewest(true, 10, false, 0));
    EXPECT_EQ(SecureSettingsRecord::SlotSelection::second,
              SecureSettingsRecord::chooseNewest(true, 10, true, 11));
    EXPECT_EQ(SecureSettingsRecord::SlotSelection::first,
              SecureSettingsRecord::chooseNewest(true, maximum, true, maximum - 1U));
}

template <std::size_t Size>
void setText(std::array<char, Size>& destination, const char* const text) noexcept {
    destination.fill('\0');
    const std::size_t length = std::strlen(text);
    EXPECT_TRUE(length < destination.size());
    if (length < destination.size()) {
        std::memcpy(destination.data(), text, length);
    }
}

void testPersistentSettingsRoundTrip() noexcept {
    persistent_settings::Data source{};
    source.wifi.configured = true;
    source.wifi.dhcp = false;
    setText(source.wifi.ssid, "Siec testowa");
    setText(source.wifi.password, "bezpieczne-haslo");
    source.wifi.ip = 0x0101A8C0U;
    source.wifi.netmask = 0x00FFFFFFU;
    source.wifi.gateway = 0x0101A8C0U;
    source.wifi.dns_primary = 0x08080808U;
    source.mqtt.configured = true;
    setText(source.mqtt.uri, "mqtt://192.168.1.10:1883");
    setText(source.mqtt.username, "daniel");
    setText(source.mqtt.password, "mqtt-secret");
    setText(source.mqtt.topic_prefix, "sterownik-led-test");
    setText(source.mqtt.discovery_prefix, "ha-test");
    source.ina_current_correction_ppm = -12'500;
    source.temperature_assignments.rom_ids[0] = makeDs18b20Rom(0x20U);
    source.temperature_assignments.rom_ids[1] = makeDs18b20Rom(0x40U);
    source.web.configured = true;
    source.web.salt[0] = 0x31;
    source.web.verifier[0] = 0xA7;

    SecureSettingsRecord::Payload payload{};
    std::size_t payload_size = 0;
    EXPECT_EQ(persistent_settings::CodecResult::ok,
              persistent_settings::encode(source, payload.data(), payload.size(), payload_size));
    EXPECT_TRUE(payload_size < payload.size());

    persistent_settings::Data decoded{};
    EXPECT_EQ(persistent_settings::CodecResult::ok,
              persistent_settings::decode(payload.data(), payload_size, decoded));
    EXPECT_TRUE(decoded.wifi.configured);
    EXPECT_TRUE(!decoded.wifi.dhcp);
    EXPECT_TRUE(decoded.wifi.ssid == source.wifi.ssid);
    EXPECT_TRUE(decoded.wifi.password == source.wifi.password);
    EXPECT_EQ(source.wifi.ip, decoded.wifi.ip);
    EXPECT_EQ(source.wifi.netmask, decoded.wifi.netmask);
    EXPECT_EQ(source.wifi.gateway, decoded.wifi.gateway);
    EXPECT_EQ(source.wifi.dns_primary, decoded.wifi.dns_primary);
    EXPECT_TRUE(decoded.mqtt.configured);
    EXPECT_TRUE(decoded.mqtt.uri == source.mqtt.uri);
    EXPECT_TRUE(decoded.mqtt.username == source.mqtt.username);
    EXPECT_TRUE(decoded.mqtt.password == source.mqtt.password);
    EXPECT_TRUE(decoded.mqtt.topic_prefix == source.mqtt.topic_prefix);
    EXPECT_TRUE(decoded.mqtt.discovery_prefix == source.mqtt.discovery_prefix);
    EXPECT_EQ(source.ina_current_correction_ppm, decoded.ina_current_correction_ppm);
    EXPECT_TRUE(source.temperature_assignments.rom_ids == decoded.temperature_assignments.rom_ids);
    EXPECT_TRUE(decoded.web.configured);
    EXPECT_TRUE(decoded.web.salt == source.web.salt);
    EXPECT_TRUE(decoded.web.verifier == source.web.verifier);
}

void testPersistentSettingsEmptyRecordUsesDefaults() noexcept {
    persistent_settings::Data source{};
    SecureSettingsRecord::Payload payload{};
    std::size_t payload_size = 0;
    EXPECT_EQ(persistent_settings::CodecResult::ok,
              persistent_settings::encode(source, payload.data(), payload.size(), payload_size));
    EXPECT_EQ(8U, payload_size);

    persistent_settings::Data decoded{};
    EXPECT_EQ(persistent_settings::CodecResult::ok,
              persistent_settings::decode(payload.data(), payload_size, decoded));
    EXPECT_TRUE(!decoded.wifi.configured);
    EXPECT_TRUE(!decoded.mqtt.configured);
    EXPECT_TRUE(!decoded.web.configured);
    EXPECT_EQ(0, decoded.ina_current_correction_ppm);
    EXPECT_EQ(0U, decoded.temperature_assignments.rom_ids[0]);
    EXPECT_EQ(0U, decoded.temperature_assignments.rom_ids[1]);
    EXPECT_TRUE(std::strcmp(decoded.mqtt.topic_prefix.data(),
                            persistent_settings::kDefaultTopicPrefix) == 0);
    EXPECT_TRUE(std::strcmp(decoded.mqtt.discovery_prefix.data(),
                            persistent_settings::kDefaultDiscoveryPrefix) == 0);
}

void testPersistentSettingsRejectsEmptyWebVerifier() noexcept {
    persistent_settings::Data settings{};
    SecureSettingsRecord::Payload payload{};
    std::size_t size = 0;
    settings.web.configured = true;
    settings.web.salt[0] = 1;
    EXPECT_EQ(persistent_settings::CodecResult::invalid_data,
              persistent_settings::encode(settings, payload.data(), payload.size(), size));
    settings.web.verifier[0] = 1;
    settings.web.salt[0] = 0;
    EXPECT_EQ(persistent_settings::CodecResult::invalid_data,
              persistent_settings::encode(settings, payload.data(), payload.size(), size));
}

void testPersistentSettingsRejectsInvalidTemperatureAssignments() noexcept {
    persistent_settings::Data source{};
    SecureSettingsRecord::Payload payload{};
    std::size_t payload_size = 0;

    source.temperature_assignments.rom_ids[0] = makeDs18b20Rom(0x20U);
    source.temperature_assignments.rom_ids[1] = source.temperature_assignments.rom_ids[0];
    EXPECT_EQ(persistent_settings::CodecResult::invalid_data,
              persistent_settings::encode(source, payload.data(), payload.size(), payload_size));

    source.temperature_assignments.rom_ids[1] = makeDs18b20Rom(0x40U) ^ (std::uint64_t{1} << 8U);
    EXPECT_EQ(persistent_settings::CodecResult::invalid_data,
              persistent_settings::encode(source, payload.data(), payload.size(), payload_size));
}

void testPersistentSettingsRejectsMalformedAndOversizedData() noexcept {
    persistent_settings::Data source{};
    source.wifi.configured = true;
    source.wifi.dhcp = true;
    source.wifi.ssid.fill('s');
    source.wifi.ssid.back() = '\0';
    source.wifi.password.fill('w');
    source.wifi.password.back() = '\0';
    source.mqtt.configured = true;
    source.mqtt.uri.fill('u');
    std::memcpy(source.mqtt.uri.data(), "mqtt://", 7);
    source.mqtt.uri.back() = '\0';
    source.mqtt.username.fill('n');
    source.mqtt.username.back() = '\0';
    source.mqtt.password.fill('p');
    source.mqtt.password.back() = '\0';
    source.mqtt.topic_prefix.fill('t');
    source.mqtt.topic_prefix.back() = '\0';
    source.mqtt.discovery_prefix.fill('d');
    source.mqtt.discovery_prefix.back() = '\0';

    SecureSettingsRecord::Payload payload{};
    std::size_t payload_size = 0;
    EXPECT_EQ(persistent_settings::CodecResult::buffer_too_small,
              persistent_settings::encode(source, payload.data(), payload.size(), payload_size));
    EXPECT_EQ(0U, payload_size);

    persistent_settings::Data empty{};
    EXPECT_EQ(persistent_settings::CodecResult::ok,
              persistent_settings::encode(empty, payload.data(), payload.size(), payload_size));
    payload[6] = static_cast<std::uint8_t>(payload[6] + 1U);
    persistent_settings::Data decoded{};
    EXPECT_EQ(persistent_settings::CodecResult::invalid_data,
              persistent_settings::decode(payload.data(), payload_size, decoded));
}
} // namespace

void testLocalControlMappingAndParsing() noexcept {
    local_control::Config config{};
    EXPECT_TRUE(local_control::valid(config));
    EXPECT_EQ(3U, config.button_masks[0]);
    EXPECT_EQ(2U, config.button_masks[1]);
    EXPECT_EQ(0U, config.off_delay_seconds[0]);
    for (const auto mask : local_control::kButtonMasks) {
        std::uint8_t parsed = 255;
        const auto* option = local_control::optionForMask(mask);
        EXPECT_TRUE(local_control::parseMask(option, std::strlen(option), parsed));
        EXPECT_EQ(mask, parsed);
    }
    std::uint8_t mask = 0;
    EXPECT_TRUE(!local_control::parseMask("Kanal 1x", 8, mask));
    EXPECT_TRUE(!local_control::parseMask("Kanal 1\0", 8, mask));
    std::uint16_t seconds = 123;
    EXPECT_TRUE(local_control::parseDelay("3600", 4, seconds));
    EXPECT_EQ(3600U, seconds);
    EXPECT_TRUE(!local_control::parseDelay("3601", 4, seconds));
    EXPECT_TRUE(!local_control::parseDelay("-1", 2, seconds));
    EXPECT_TRUE(!local_control::parseDelay("1.5", 3, seconds));
    EXPECT_TRUE(!local_control::parseDelay("10x", 3, seconds));
    EXPECT_TRUE(!local_control::parseDelay(nullptr, 0, seconds));
    EXPECT_TRUE(!local_control::parseDelay("65536", 5, seconds));
    EXPECT_TRUE(local_control::parseDelay("0", 1, seconds));
    EXPECT_EQ(0U, seconds);
    config.button_masks[1] = 32;
    EXPECT_TRUE(!local_control::valid(config));
}

void testLocalControlGroupAndDimming() noexcept {
    std::array<bool, 5> on{};
    EXPECT_TRUE(!local_control::groupShouldTurnOn(0, on));
    EXPECT_TRUE(local_control::groupShouldTurnOn(3, on));
    on[0] = true;
    EXPECT_TRUE(local_control::groupShouldTurnOn(3, on));
    EXPECT_TRUE(!local_control::groupShouldTurnOn(1, on));
    on[1] = true;
    EXPECT_TRUE(!local_control::groupShouldTurnOn(3, on));
    EXPECT_TRUE(local_control::groupShouldTurnOn(31, on));
    EXPECT_EQ(30U, local_control::scaledBrightness(40, 80, 60));
    EXPECT_EQ(50U, local_control::scaledBrightness(40, 80, 100));
    EXPECT_EQ(1U, local_control::scaledBrightness(1, 100, 1));
}

void testPirAutomationTimersAndManualPriority() noexcept {
    using Action = PirAutomation::Action;
    PirAutomation first, second;
    EXPECT_EQ(Action::none, first.update(true, false, 0, 0));
    // An already HIGH input at startup is handled without requiring a new edge.
    EXPECT_EQ(Action::turn_on, first.update(true, false, 10, 100));
    EXPECT_EQ(Action::none, second.update(false, false, 10, 100));
    EXPECT_EQ(Action::none, first.update(true, true, 1000, 100));
    EXPECT_EQ(Action::none, first.update(false, true, 1099, 100));
    EXPECT_EQ(Action::none, first.update(true, true, 1099, 100));
    EXPECT_EQ(Action::none, first.update(false, true, 1198, 100));
    EXPECT_EQ(Action::turn_off, first.update(false, true, 1199, 100));
    EXPECT_EQ(Action::none, first.update(false, false, 1200, 100));
    EXPECT_EQ(Action::turn_on, first.update(true, false, 1300, 100));
    first.manualOverride(true);
    EXPECT_EQ(Action::none, first.update(true, false, 1301, 100));
    EXPECT_EQ(Action::none, first.update(false, false, 1302, 100));
    EXPECT_EQ(Action::turn_on, first.update(true, false, 1303, 100));
    first.manualOverride(true); // Manual ON is never owned by the PIR timer.
    EXPECT_EQ(Action::none, first.update(false, true, 5000, 100));
    EXPECT_EQ(Action::none, first.update(true, true, 6000, 100));
    EXPECT_EQ(Action::none, first.update(false, true, 7000, 100));
    EXPECT_EQ(Action::none, first.update(false, true, 8000, 0));
}

void testPirAutomationOverflowAndDisable() noexcept {
    using Action = PirAutomation::Action;
    PirAutomation pir;
    EXPECT_EQ(Action::turn_on, pir.update(true, false, 0xFFFFFFF0U, 100));
    EXPECT_EQ(Action::none, pir.update(false, true, 83, 100));
    EXPECT_EQ(Action::turn_off, pir.update(false, true, 84, 100));
    EXPECT_EQ(Action::turn_on, pir.update(true, false, 100, 100));
    EXPECT_EQ(Action::turn_off, pir.update(true, true, 101, 0));
    EXPECT_EQ(Action::none, pir.update(true, false, 102, 0));
}

void testLocalConfigNvramRecovery() noexcept {
    local_control::Config config{};
    config.button_masks[0] = 3;
    config.button_masks[1] = 0;
    config.off_delay_seconds = {{60, 120}};
    auto record = local_control::encodeRecord(config, 0xFFFFFFFFU);
    local_control::Config decoded{};
    std::uint32_t sequence = 0;
    EXPECT_TRUE(local_control::decodeRecord(record, decoded, sequence));
    EXPECT_TRUE(local_control::equal(config, decoded));
    EXPECT_EQ(0xFFFFFFFFU, sequence);
    for (std::size_t index = 0; index < record.size(); ++index) {
        auto corrupt = record;
        corrupt[index] ^= 1;
        EXPECT_TRUE(!local_control::decodeRecord(corrupt, decoded, sequence));
    }
    auto next = config;
    next.off_delay_seconds[0] = 3600;
    std::array<local_control::Record, 2> slots{{record, local_control::encodeRecord(next, 0)}};
    EXPECT_EQ(1, local_control::newestRecord(slots, decoded, sequence));
    EXPECT_TRUE(local_control::equal(next, decoded));
    // Simulate interrupted writes at every byte before committing the second slot.
    for (std::size_t size = 0; size < record.size(); ++size) {
        slots[1].fill(0);
        const auto pending = local_control::encodeRecord(next, 0);
        for (std::size_t index = 0; index < size; ++index) {
            slots[1][index] = pending[index];
        }
        EXPECT_EQ(0, local_control::newestRecord(slots, decoded, sequence));
        EXPECT_TRUE(local_control::equal(config, decoded));
    }
    slots = {};
    EXPECT_EQ(-1, local_control::newestRecord(slots, decoded, sequence));
}

void testLocalControlDiscovery() noexcept {
    cJSON* components = cJSON_CreateObject();
    EXPECT_TRUE(components != nullptr);
    EXPECT_TRUE(local_control::appendDiscovery(components, "led/device", "device"));
    EXPECT_EQ(20, cJSON_GetArraySize(components));
    cJSON* key = cJSON_GetObjectItemCaseSensitive(components, "key_1");
    EXPECT_TRUE(key != nullptr);
    EXPECT_TRUE(std::strcmp(cJSON_GetObjectItemCaseSensitive(key, "entity_category")->valuestring,
                            "config") == 0);
    EXPECT_TRUE(std::strcmp(cJSON_GetObjectItemCaseSensitive(key, "command_topic")->valuestring,
                            "led/device/config/key/1/set") == 0);
    EXPECT_EQ(8, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(key, "options")));
    EXPECT_TRUE(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(key, "retain")));
    cJSON* delay = cJSON_GetObjectItemCaseSensitive(components, "pir_delay_2");
    EXPECT_EQ(3600, cJSON_GetObjectItemCaseSensitive(delay, "max")->valueint);
    EXPECT_EQ(0, cJSON_GetObjectItemCaseSensitive(delay, "min")->valueint);
    EXPECT_TRUE(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(delay, "optimistic")));
    cJSON_Delete(components);
}

void testMqttSyncMachine() noexcept {
    MqttSyncMachine sync;
    sync.onConnected();
    EXPECT_TRUE(sync.canQueueBirth(0));
    EXPECT_TRUE(sync.canSubscribe(0));
    EXPECT_TRUE(!sync.canQueueDiscovery(0));
    sync.birthQueued();
    sync.subscribeSent(10, 100);
    EXPECT_TRUE(!sync.canSubscribe(101));
    EXPECT_EQ(MqttSyncMachine::SubackResult::ignored, sync.onSuback(9, true, 102));
    EXPECT_EQ(MqttSyncMachine::SubackResult::accepted, sync.onSuback(10, true, 103));
    EXPECT_EQ(1U, sync.subscriptionIndex());

    sync.subscribeFailed(200);
    EXPECT_TRUE(!sync.canSubscribe(2'199));
    EXPECT_TRUE(sync.canSubscribe(2'200));
    sync.subscribeSent(11, 2'200);
    EXPECT_TRUE(!sync.pollSubackTimeout(7'199));
    EXPECT_TRUE(sync.pollSubackTimeout(7'200));
    EXPECT_TRUE(!sync.canSubscribe(11'199));
    EXPECT_TRUE(sync.canSubscribe(11'200));
    sync.subscribeSent(12, 11'200);
    EXPECT_EQ(MqttSyncMachine::SubackResult::rejected, sync.onSuback(12, false, 11'201));
    EXPECT_TRUE(!sync.canSubscribe(19'200));
    EXPECT_TRUE(sync.canSubscribe(19'201));

    for (std::size_t index = 1; index < MqttSyncMachine::kSubscriptionCount; ++index) {
        const int id = static_cast<int>(100 + index);
        sync.subscribeSent(id, static_cast<std::uint32_t>(20'000 + index));
        EXPECT_EQ(MqttSyncMachine::SubackResult::accepted,
                  sync.onSuback(id, true, static_cast<std::uint32_t>(20'001 + index)));
    }
    EXPECT_TRUE(sync.subscriptionsReady());
    EXPECT_TRUE(sync.canQueueDiscovery(21'000));
    sync.discoveryFailed(21'000);
    EXPECT_TRUE(!sync.canQueueDiscovery(25'999));
    EXPECT_TRUE(sync.canQueueDiscovery(26'000));
    EXPECT_TRUE(!sync.canSubscribe(26'000));
    sync.discoveryQueued(501, 26'000);
    EXPECT_TRUE(sync.discoveryQueued());
    EXPECT_TRUE(!sync.discoveryConfirmed());
    EXPECT_TRUE(!sync.confirmDiscovery(500));
    EXPECT_TRUE(!sync.pollPubackTimeout(60'999));
    EXPECT_TRUE(sync.pollPubackTimeout(61'000));
    EXPECT_TRUE(!sync.discoveryQueued());
    EXPECT_TRUE(!sync.canQueueDiscovery(70'999));
    EXPECT_TRUE(sync.canQueueDiscovery(71'000));
    // A late PUBACK for the still-pending outbox item cancels the retry.
    EXPECT_TRUE(sync.confirmDiscovery(501));
    EXPECT_TRUE(sync.discoveryConfirmed());
    EXPECT_TRUE(!sync.canQueueDiscovery(71'000));

    sync.onBirth();
    EXPECT_TRUE(sync.subscriptionsReady());
    EXPECT_TRUE(!sync.canSubscribe(30'000));
    EXPECT_TRUE(sync.canQueueBirth(30'000));
    EXPECT_TRUE(!sync.discoveryConfirmed());
    sync.birthQueued();
    EXPECT_TRUE(sync.canQueueDiscovery(30'000));
    sync.onConnected();
    EXPECT_EQ(0U, sync.subscriptionIndex());
    EXPECT_TRUE(!sync.subscriptionsReady());
    EXPECT_TRUE(sync.canQueueBirth(0));
    EXPECT_EQ(MqttSyncMachine::SubackResult::ignored, sync.onSuback(501, true, 0));
    EXPECT_TRUE(!sync.confirmDiscovery(501));

    MqttSyncMachine missed_puback;
    missed_puback.onConnected();
    missed_puback.birthQueued();
    for (std::size_t index = 0; index < MqttSyncMachine::kSubscriptionCount; ++index) {
        const int id = static_cast<int>(index + 1U);
        missed_puback.subscribeSent(id, 0);
        EXPECT_EQ(MqttSyncMachine::SubackResult::accepted, missed_puback.onSuback(id, true, 1));
    }
    missed_puback.discoveryQueued(601, 100);
    EXPECT_TRUE(missed_puback.pollPubackTimeout(35'100));
    EXPECT_TRUE(missed_puback.canQueueDiscovery(40'100));
    missed_puback.discoveryQueued(602, 40'100);
    EXPECT_TRUE(!missed_puback.confirmDiscovery(601));
    EXPECT_TRUE(missed_puback.confirmDiscovery(602));

    sync.subscribeFailed(0xFFFFFF00U);
    EXPECT_TRUE(!sync.canSubscribe(1'743));
    EXPECT_TRUE(sync.canSubscribe(1'744));
}

void* CJSON_CDECL failJsonAllocation(const std::size_t size) noexcept {
    static_cast<void>(size);
    return nullptr;
}

void testDiscoveryJsonFragmentsAndFailures() noexcept {
    cJSON* const root = cJSON_CreateObject();
    EXPECT_TRUE(root != nullptr);
    if (root == nullptr) {
        return;
    }
    cJSON* const components = cJSON_AddObjectToObject(root, "cmps");
    EXPECT_TRUE(components != nullptr);
    if (components != nullptr) {
        EXPECT_TRUE(local_control::appendDiscovery(components, "sterownik-led/device", "device"));
        EXPECT_TRUE(debug_discovery::append(components, "sterownik-led/device", "device"));
        EXPECT_EQ(25, cJSON_GetArraySize(components));
        std::array<char, 24'576> payload{};
        EXPECT_TRUE(
            cJSON_PrintPreallocated(root, payload.data(), static_cast<int>(payload.size()), false));
        cJSON* const parsed = cJSON_Parse(payload.data());
        EXPECT_TRUE(parsed != nullptr);
        if (parsed != nullptr) {
            EXPECT_EQ(25, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(parsed, "cmps")));
            cJSON_Delete(parsed);
        }
        std::array<char, 64> short_payload{};
        EXPECT_TRUE(!cJSON_PrintPreallocated(root, short_payload.data(),
                                             static_cast<int>(short_payload.size()), false));
    }
    cJSON_Delete(root);

    cJSON* const empty_components = cJSON_CreateObject();
    EXPECT_TRUE(empty_components != nullptr);
    cJSON_Hooks failing_hooks{};
    failing_hooks.malloc_fn = failJsonAllocation;
    cJSON_InitHooks(&failing_hooks);
    EXPECT_TRUE(!local_control::appendDiscovery(empty_components, "base", "device"));
    EXPECT_TRUE(!debug_discovery::append(empty_components, "base", "device"));
    cJSON_InitHooks(nullptr);
    cJSON_Delete(empty_components);
}

struct DiscoveryFixture final {
    mqtt_discovery::Topics topics{};
    std::array<char, 128> base{};
    std::array<char, 160> availability{}, ota_status{}, ina_availability{};
    std::array<std::array<char, 160>, 5> command{}, state{}, ina_state{};
    std::array<std::array<char, 160>, 2> pir{}, temperature_availability{}, temperature_state{};

    explicit DiscoveryFixture(const char* prefix) noexcept {
        constexpr char device_id[] = "sterownik_led_001122334455";
        std::snprintf(base.data(), base.size(), "%s/%s", prefix, device_id);
        std::snprintf(availability.data(), availability.size(), "%s/availability", base.data());
        std::snprintf(ota_status.data(), ota_status.size(), "%s/ota/status", base.data());
        std::snprintf(ina_availability.data(), ina_availability.size(), "%s/ina228/availability",
                      base.data());
        topics.base = base.data();
        topics.availability = availability.data();
        topics.ota_status = ota_status.data();
        for (std::size_t i = 0; i < command.size(); ++i) {
            std::snprintf(command[i].data(), command[i].size(), "%s/channel/%u/set", base.data(),
                          static_cast<unsigned>(i + 1U));
            std::snprintf(state[i].data(), state[i].size(), "%s/channel/%u/state", base.data(),
                          static_cast<unsigned>(i + 1U));
            topics.command[i] = command[i].data();
            topics.state[i] = state[i].data();
        }
        for (std::size_t i = 0; i < pir.size(); ++i) {
            std::snprintf(pir[i].data(), pir[i].size(), "%s/pir/%u/state", base.data(),
                          static_cast<unsigned>(i + 1U));
            topics.pir_state[i] = pir[i].data();
        }
#if LED_CONTROLLER_INA228_ENABLED
        constexpr std::array<const char*, 5> suffix{
            {"current_ma", "bus_voltage_mv", "power_mw", "energy_wh", "die_temperature_c"}};
        topics.ina228_availability = ina_availability.data();
        for (std::size_t i = 0; i < ina_state.size(); ++i) {
            std::snprintf(ina_state[i].data(), ina_state[i].size(), "%s/ina228/%s", base.data(),
                          suffix[i]);
            topics.ina228_state[i] = ina_state[i].data();
        }
#endif
#if LED_CONTROLLER_DS18B20_ENABLED
        constexpr std::array<const char*, 2> roles{{"radiator", "enclosure"}};
        for (std::size_t i = 0; i < temperature_state.size(); ++i) {
            std::snprintf(temperature_availability[i].data(), temperature_availability[i].size(),
                          "%s/temperature/%s/availability", base.data(), roles[i]);
            std::snprintf(temperature_state[i].data(), temperature_state[i].size(),
                          "%s/temperature/%s/state_c", base.data(), roles[i]);
            topics.temperature_availability[i] = temperature_availability[i].data();
            topics.temperature_state[i] = temperature_state[i].data();
        }
#endif
    }
};

struct JsonAllocationStats final {
    std::size_t live{0};
    std::size_t peak{0};
    std::size_t allocations{0};
    std::size_t fail_at{0};
    std::array<std::size_t, 4> stage_live{};
};

JsonAllocationStats* active_json_stats = nullptr;

struct alignas(std::max_align_t) JsonAllocationHeader final {
    std::size_t size;
};

void* CJSON_CDECL trackedJsonMalloc(const std::size_t size) noexcept {
    auto& stats = *active_json_stats;
    ++stats.allocations;
    if (stats.allocations == stats.fail_at)
        return nullptr;
    auto* const block =
        static_cast<JsonAllocationHeader*>(std::malloc(sizeof(JsonAllocationHeader) + size));
    if (block == nullptr)
        return nullptr;
    block->size = size;
    stats.live += size;
    if (stats.live > stats.peak)
        stats.peak = stats.live;
    return block + 1;
}

void CJSON_CDECL trackedJsonFree(void* pointer) noexcept {
    if (pointer == nullptr)
        return;
    auto* const block = static_cast<JsonAllocationHeader*>(pointer) - 1;
    active_json_stats->live -= block->size;
    std::free(block);
}

void noteJsonStage(const mqtt_discovery::Stage stage, void* const context) noexcept {
    auto& stats = *static_cast<JsonAllocationStats*>(context);
    stats.stage_live[static_cast<std::size_t>(stage)] = stats.live;
}

void testFullDiscoveryPayload() noexcept {
    constexpr char device_id[] = "sterownik_led_001122334455";
    DiscoveryFixture fixture("sterownik-led");
    std::array<char, mqtt_discovery::kPayloadCapacity> payload{};
    JsonAllocationStats stats{};
    active_json_stats = &stats;
    cJSON_Hooks hooks{};
    hooks.malloc_fn = trackedJsonMalloc;
    hooks.free_fn = trackedJsonFree;
    cJSON_InitHooks(&hooks);
    const auto result = mqtt_discovery::build(fixture.topics, device_id, "0.10.3", payload.data(),
                                              payload.size(), noteJsonStage, &stats);
    cJSON_InitHooks(nullptr);
    active_json_stats = nullptr;
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(0U, stats.live);
    EXPECT_EQ(0U, stats.stage_live[0]);
    EXPECT_TRUE(stats.stage_live[1] > 0U);
    EXPECT_TRUE(stats.stage_live[2] <= stats.stage_live[1]);
    EXPECT_TRUE(stats.peak < 8'000U);
    EXPECT_EQ(0U, stats.stage_live[3]);
    EXPECT_TRUE(result.bytes < payload.size());
    std::printf(
        "HOST_DISCOVERY bytes=%u/%u cjson_live=%u/%u/%u/%u peak=%u allocations=%u\n",
        static_cast<unsigned>(result.bytes), static_cast<unsigned>(payload.size()),
        static_cast<unsigned>(stats.stage_live[0]), static_cast<unsigned>(stats.stage_live[1]),
        static_cast<unsigned>(stats.stage_live[2]), static_cast<unsigned>(stats.stage_live[3]),
        static_cast<unsigned>(stats.peak), static_cast<unsigned>(stats.allocations));
    if (!result.ok())
        return;
    cJSON* const parsed = cJSON_Parse(payload.data());
    EXPECT_TRUE(parsed != nullptr);
    if (parsed != nullptr) {
        cJSON* const components = cJSON_GetObjectItemCaseSensitive(parsed, "cmps");
        EXPECT_TRUE(components != nullptr);
        if (components != nullptr) {
            EXPECT_EQ(40, cJSON_GetArraySize(components));
            constexpr std::array<const char*, 40> expected_ids{{"key_1",
                                                                "key_2",
                                                                "key_3",
                                                                "key_4",
                                                                "key_5",
                                                                "pir_delay_1",
                                                                "pir_delay_2",
                                                                "lcd_mode",
                                                                "lcd_override",
                                                                "lcd_night",
                                                                "pwm_4_frequency",
                                                                "pwm_4_minimum",
                                                                "pwm_4_on_us",
                                                                "pwm_4_off_us",
                                                                "pwm_4_mode",
                                                                "pwm_5_frequency",
                                                                "pwm_5_minimum",
                                                                "pwm_5_on_us",
                                                                "pwm_5_off_us",
                                                                "pwm_5_mode",
                                                                "debug",
                                                                "reset_reason",
                                                                "uptime",
                                                                "debug_dropped",
                                                                "stack",
                                                                "channel_1",
                                                                "channel_2",
                                                                "channel_3",
                                                                "channel_4",
                                                                "channel_5",
                                                                "pir_1",
                                                                "pir_2",
                                                                "ota_status",
                                                                "ina228_current",
                                                                "ina228_bus_voltage",
                                                                "ina228_power",
                                                                "ina228_energy",
                                                                "ina228_die_temperature",
                                                                "temperature_radiator",
                                                                "temperature_enclosure"}};
            for (const char* const id : expected_ids) {
                EXPECT_TRUE(cJSON_GetObjectItemCaseSensitive(components, id) != nullptr);
            }
            for (cJSON* item = components->child; item != nullptr; item = item->next) {
                cJSON* const id = cJSON_GetObjectItemCaseSensitive(item, "unique_id");
                EXPECT_TRUE(cJSON_IsString(id));
                EXPECT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(item, "p")));
                EXPECT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(item, "state_topic")));
                for (cJSON* other = item->next; other != nullptr; other = other->next) {
                    cJSON* const other_id = cJSON_GetObjectItemCaseSensitive(other, "unique_id");
                    if (cJSON_IsString(id) && cJSON_IsString(other_id))
                        EXPECT_TRUE(std::strcmp(id->valuestring, other_id->valuestring) != 0);
                }
            }
            for (std::size_t i = 0; i < fixture.command.size(); ++i) {
                std::array<char, 24> component_id{};
                std::snprintf(component_id.data(), component_id.size(), "channel_%u",
                              static_cast<unsigned>(i + 1U));
                cJSON* const channel =
                    cJSON_GetObjectItemCaseSensitive(components, component_id.data());
                EXPECT_TRUE(channel != nullptr);
                if (channel != nullptr) {
                    const cJSON* const command =
                        cJSON_GetObjectItemCaseSensitive(channel, "command_topic");
                    const cJSON* const state =
                        cJSON_GetObjectItemCaseSensitive(channel, "state_topic");
                    EXPECT_TRUE(cJSON_IsString(command) &&
                                std::strcmp(command->valuestring, fixture.command[i].data()) == 0);
                    EXPECT_TRUE(cJSON_IsString(state) &&
                                std::strcmp(state->valuestring, fixture.state[i].data()) == 0);
                }
            }
            EXPECT_TRUE(cJSON_GetObjectItemCaseSensitive(components, "ota_status") != nullptr);
            EXPECT_TRUE(cJSON_GetObjectItemCaseSensitive(components, "ina228_current") != nullptr);
            EXPECT_TRUE(cJSON_GetObjectItemCaseSensitive(components, "temperature_enclosure") !=
                        nullptr);
        }
        cJSON* const availability = cJSON_GetObjectItemCaseSensitive(parsed, "availability");
        EXPECT_EQ(1, cJSON_GetArraySize(availability));
        const cJSON* const device = cJSON_GetObjectItemCaseSensitive(parsed, "dev");
        EXPECT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(device, "ids")));
        EXPECT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(device, "mf")));
        EXPECT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(device, "sw")));
        cJSON_Delete(parsed);
    }
    std::array<char, 64> short_payload{};
    const auto short_result = mqtt_discovery::build(fixture.topics, device_id, "0.10.3",
                                                    short_payload.data(), short_payload.size());
    EXPECT_EQ(mqtt_discovery::Failure::buffer, short_result.failure);
    EXPECT_EQ('\0', short_payload[0]);
    DiscoveryFixture long_fixture(
        "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    const auto long_result = mqtt_discovery::build(long_fixture.topics, device_id, "0.10.3",
                                                   payload.data(), payload.size());
    EXPECT_TRUE(long_result.ok());
    std::printf("HOST_DISCOVERY max_prefix_bytes=%u/%u\n", static_cast<unsigned>(long_result.bytes),
                static_cast<unsigned>(payload.size()));

    const std::array<std::size_t, 4> failure_points{
        {1U, 100U, stats.allocations / 2U, stats.allocations}};
    for (std::size_t fail_at : failure_points) {
        JsonAllocationStats failed{};
        failed.fail_at = fail_at;
        active_json_stats = &failed;
        cJSON_InitHooks(&hooks);
        const auto failed_result = mqtt_discovery::build(fixture.topics, device_id, "0.10.3",
                                                         payload.data(), payload.size());
        cJSON_InitHooks(nullptr);
        active_json_stats = nullptr;
        EXPECT_TRUE(!failed_result.ok());
        EXPECT_EQ(0U, failed.live);
    }
}

void testPowerFadeDoesNotPublishIntermediateLevels() noexcept {
    ChannelState state(65);
    DutyTransition fade;
    MqttPublishTracker tracker;
    const auto field = MqttPublishTracker::Field::channel_1;
    state.turnOn();
    fade.reset(0, 0);
    static_cast<void>(fade.retarget(state.targetDuty(4095), 250, 0));
    unsigned messages = 0;
    for (std::uint32_t tick = 0; tick <= 250; tick += 5) {
        static_cast<void>(fade.update(tick));
        const std::uint64_t fingerprint = state.brightness() | (state.isOn() ? 256U : 0U);
        if (tracker.needsPublish(field, fingerprint)) {
            ++messages;
            tracker.markPublished(field, fingerprint);
        }
    }
    EXPECT_EQ(1U, messages);
    state.turnOff();
    static_cast<void>(fade.retarget(0, 250, 250));
    for (std::uint32_t tick = 250; tick <= 500; tick += 5) {
        static_cast<void>(fade.update(tick));
        const auto fingerprint = state.brightness();
        if (tracker.needsPublish(field, fingerprint)) {
            ++messages;
            tracker.markPublished(field, fingerprint);
        }
    }
    EXPECT_EQ(2U, messages);
    state.setBrightness(40);
    EXPECT_TRUE(tracker.needsPublish(field, state.brightness()));
}

void testBacklightNightAndMotion() noexcept {
    BacklightPolicy policy;
    const auto mode = local_control::BacklightMode::automatic;
    EXPECT_TRUE(policy.update(mode, false, false, 0, 100));
    EXPECT_TRUE(!policy.update(mode, true, false, 1, 100));
    EXPECT_TRUE(policy.update(mode, true, true, 2, 100));
    EXPECT_TRUE(policy.update(mode, true, true, 200, 100));
    EXPECT_TRUE(policy.update(mode, true, false, 299, 100));
    EXPECT_TRUE(!policy.update(mode, true, false, 300, 100));
    EXPECT_TRUE(policy.update(mode, false, false, 301, 100));
    EXPECT_TRUE(!policy.update(mode, true, true, 302, 0));
}

void testBacklightTemporaryButtonAndPermanentOff() noexcept {
    BacklightPolicy policy;
    const auto off = local_control::BacklightMode::always_off;
    EXPECT_TRUE(!policy.update(off, false, true, 0, 100));
    policy.toggle(10, 120);
    EXPECT_TRUE(policy.update(off, true, true, 129, 100));
    EXPECT_TRUE(!policy.update(off, false, true, 130, 100));
    const auto automatic = local_control::BacklightMode::automatic;
    EXPECT_TRUE(policy.update(automatic, false, false, 200, 100));
    policy.toggle(201, 120);
    EXPECT_TRUE(!policy.update(automatic, false, true, 300, 100));
    EXPECT_TRUE(policy.update(automatic, false, true, 321, 100));
    policy.toggle(322, 120);
    policy.cancelOverride();
    EXPECT_TRUE(policy.update(local_control::BacklightMode::always_on, true, false, 323, 100));
}

void testBacklightOverflowAndConfigRecord() noexcept {
    BacklightPolicy policy;
    const auto off = local_control::BacklightMode::always_off;
    EXPECT_TRUE(!policy.update(off, true, false, 0xFFFFFFF0U, 100));
    policy.toggle(0xFFFFFFF0U, 32);
    EXPECT_TRUE(policy.update(off, true, false, 15, 100));
    EXPECT_TRUE(!policy.update(off, true, false, 16, 100));
    local_control::Config config;
    config.backlight_mode = off;
    config.lcd_override_seconds = 3600;
    local_control::Config decoded;
    std::uint32_t sequence = 0;
    EXPECT_TRUE(
        local_control::decodeRecord(local_control::encodeRecord(config, 5), decoded, sequence));
    EXPECT_TRUE(local_control::equal(config, decoded));
    config.lcd_override_seconds = 0;
    EXPECT_TRUE(!local_control::valid(config));
    config.lcd_override_seconds = 120;
    config.backlight_mode = static_cast<local_control::BacklightMode>(3);
    EXPECT_TRUE(!local_control::valid(config));
}

void testDebugSession() noexcept {
    DebugBuffer buffer;
    DebugBuffer::Message message{};
    EXPECT_TRUE(!buffer.active(0));
    EXPECT_TRUE(!buffer.push("off", 0));
    buffer.setEnabled(true, 10);
    EXPECT_TRUE(buffer.push("first", 11));
    EXPECT_TRUE(buffer.pop(message, 12));
    EXPECT_TRUE(std::strcmp(message.data(), "first") == 0);
    EXPECT_TRUE(buffer.active(609));
    EXPECT_TRUE(!buffer.active(610));
    EXPECT_TRUE(!buffer.pop(message, 610));
    buffer.setEnabled(true, 700);
    EXPECT_TRUE(buffer.push("secret old session", 701));
    buffer.setEnabled(false, 702);
    buffer.setEnabled(true, 703);
    EXPECT_TRUE(!buffer.pop(message, 704));
}
void testWebLogRing() noexcept {
    WebLogBuffer buffer;
    WebLogBuffer::Entry entry{};
    bool gap = false;
    EXPECT_TRUE(!buffer.nextAfter(0, entry, gap));
    for (std::size_t index = 0; index < WebLogBuffer::kCapacity + 3U; ++index)
        buffer.push("line");
    EXPECT_TRUE(buffer.nextAfter(1, entry, gap));
    EXPECT_TRUE(gap);
    EXPECT_EQ(4U, entry.sequence);
    EXPECT_TRUE(std::strcmp(entry.text.data(), "line") == 0);
    EXPECT_TRUE(buffer.nextAfter(entry.sequence, entry, gap));
    EXPECT_EQ(5U, entry.sequence);
    EXPECT_TRUE(!gap);
    EXPECT_TRUE(!buffer.nextAfter(buffer.latest(), entry, gap));
}
void testDebugOverflowAndRenewal() noexcept {
    DebugBuffer buffer;
    buffer.setEnabled(true, 0xFFFFFF00U);
    EXPECT_TRUE(buffer.active(0xFFFFFF00U + 599U));
    EXPECT_TRUE(!buffer.active(0xFFFFFF00U + 600U));
    buffer.setEnabled(true, 0);
    buffer.setEnabled(true, 599);
    EXPECT_TRUE(buffer.active(1198));
    EXPECT_TRUE(!buffer.active(1199));
    buffer.setEnabled(true, 1200);
    for (unsigned i = 0; i < 40; ++i) {
        char text[16]{};
        std::snprintf(text, sizeof(text), "%u", i);
        EXPECT_TRUE(buffer.push(text, 1201));
    }
    EXPECT_EQ(8U, buffer.dropped());
    DebugBuffer::Message message{};
    EXPECT_TRUE(buffer.pop(message, 1202));
    EXPECT_TRUE(std::strcmp(message.data(), "8") == 0);
    buffer.setEnabled(false, 1203);
    EXPECT_TRUE(!buffer.pop(message, 1204));
    buffer.setEnabled(true, 1205);
    EXPECT_EQ(0U, buffer.dropped());
    std::array<char, 512> long_line{};
    long_line.fill('a');
    long_line.back() = 0;
    EXPECT_TRUE(buffer.push(long_line.data(), 1206));
    EXPECT_TRUE(buffer.pop(message, 1207));
    EXPECT_EQ(255U, std::strlen(message.data()));
}
void testDebugDiscovery() noexcept {
    cJSON* root = cJSON_CreateObject();
    EXPECT_TRUE(debug_discovery::append(root, "led/device", "device"));
    EXPECT_EQ(5, cJSON_GetArraySize(root));
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "debug");
    EXPECT_TRUE(std::strcmp(cJSON_GetObjectItemCaseSensitive(item, "command_topic")->valuestring,
                            "led/device/debug/set") == 0);
    EXPECT_TRUE(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(item, "retain")));
    EXPECT_TRUE(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(item, "optimistic")));
    item = cJSON_GetObjectItemCaseSensitive(root, "uptime");
    EXPECT_TRUE(std::strcmp(cJSON_GetObjectItemCaseSensitive(item, "value_template")->valuestring,
                            "{{ value_json.uptime_s }}") == 0);
    cJSON_Delete(root);
    EXPECT_TRUE(!debug_discovery::append(nullptr, "x", "y"));
}

void testPwmConstraints() noexcept {
    pwm_config::Config c{};
    EXPECT_TRUE(pwm_config::valid(c));
    for (unsigned duty = 0; duty < 4096; ++duty)
        EXPECT_EQ(duty, pwm_config::constrain(duty, c));
    c.frequency_hz = 1000;
    c.minimum_percent = 20;
    c.on_index = 7;
    c.off_index = 7;
    EXPECT_TRUE(pwm_config::valid(c));
    EXPECT_EQ(0U, pwm_config::constrain(0, c));
    EXPECT_EQ(819U, pwm_config::constrain(1, c));
    EXPECT_EQ(3686U, pwm_config::constrain(4095, c));
    for (unsigned duty = 1; duty < 4096; ++duty) {
        auto actual = pwm_config::constrain(duty, c);
        EXPECT_TRUE(actual >= 819 && actual <= 3686);
    }
    c.minimum_percent = 100;
    EXPECT_TRUE(!pwm_config::valid(c));
    c.minimum_percent = 0;
    c.on_index = 15;
    EXPECT_TRUE(!pwm_config::valid(c));
    c.on_index = 0;
    c.off_index = 0;
    c.frequency_hz = 99;
    EXPECT_TRUE(!pwm_config::valid(c));
    c.frequency_hz = 19532;
    EXPECT_TRUE(!pwm_config::valid(c));
    c.frequency_hz = 100;
    c.on_off = true;
    EXPECT_EQ(4096U, pwm_config::constrain(1, c));
    EXPECT_EQ(0U, pwm_config::constrain(0, c));
    std::uint16_t v = 0;
    EXPECT_TRUE(pwm_config::parse(0, "19531", 5, v));
    EXPECT_EQ(19531U, v);
    EXPECT_TRUE(!pwm_config::parse(0, "99999", 5, v));
    EXPECT_TRUE(!pwm_config::parse(1, "-1", 2, v));
    EXPECT_TRUE(!pwm_config::parse(1, "1.0", 3, v));
    EXPECT_TRUE(!pwm_config::parse(2, "3", 1, v));
    EXPECT_TRUE(pwm_config::parse(2, "100", 3, v));
    EXPECT_EQ(7U, v);
    EXPECT_TRUE(pwm_config::parse(4, "ON/OFF", 6, v));
    EXPECT_EQ(1U, v);
}
void testPwmNvramMigration() noexcept {
    // Known v1 layout: mapping, delays and backlight must survive decoding with defaults for PWM.
    local_control::Record old{};
    old[0] = 'L';
    old[1] = 'C';
    old[2] = 'F';
    old[3] = 1;
    old[4] = 42;
    old[8] = 3;
    old[9] = 0;
    old[10] = 4;
    old[11] = 8;
    old[12] = 16;
    old[13] = 60;
    old[15] = 120;
    old[17] = 120;
    old[19] = 1;
    std::uint32_t crc = 0xFFFFFFFFU;
    for (unsigned i = 0; i < 23; ++i) {
        crc ^= old[i];
        for (unsigned j = 0; j < 8; ++j)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320U : 0U);
    }
    crc = ~crc;
    for (unsigned i = 0; i < 4; ++i)
        old[23 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
    old[27] = local_control::kCommit;
    local_control::Config config{};
    std::uint32_t seq = 0;
    EXPECT_TRUE(local_control::decodeRecord(old, config, seq));
    EXPECT_EQ(42U, seq);
    EXPECT_EQ(3U, config.button_masks[0]);
    EXPECT_EQ(120U, config.off_delay_seconds[1]);
    EXPECT_EQ(19531U, config.pwm[0].frequency_hz);
    config.pwm[0] = {100, 25, 10, 10, false};
    config.pwm[1] = {1000, 10, 3, 4, true};
    const auto record = local_control::encodeRecord(config, 43);
    local_control::Config decoded{};
    EXPECT_TRUE(local_control::decodeRecord(record, decoded, seq));
    EXPECT_TRUE(local_control::equal(config, decoded));
    for (unsigned i = 0; i < 28; ++i) {
        auto broken = record;
        broken[i] ^= 1;
        EXPECT_TRUE(!local_control::decodeRecord(broken, decoded, seq));
    }
    std::array<local_control::Record, 2> slots{{old, record}};
    for (unsigned bytes = 0; bytes < 28; ++bytes) {
        slots[1].fill(0);
        for (unsigned i = 0; i < bytes; ++i)
            slots[1][i] = record[i];
        EXPECT_EQ(0, local_control::newestRecord(slots, decoded, seq));
    }
}
void testLocalOtaImageHeader() noexcept {
    std::array<char, 288> image{};
    image[0] = static_cast<char>(0xE9);
    image[32] = 0x32;
    image[33] = 0x54;
    image[34] = static_cast<char>(0xCD);
    image[35] = static_cast<char>(0xAB);
    std::memcpy(image.data() + 48, "0.9.1", sizeof("0.9.1"));
    std::memcpy(image.data() + 80, "led_controller", sizeof("led_controller"));
    EXPECT_TRUE(
        local_ota_validation::header(image.data(), image.size(), "led_controller", "0.9.0"));
    EXPECT_TRUE(!local_ota_validation::header(image.data(), 287, "led_controller", "0.9.0"));
    EXPECT_TRUE(
        !local_ota_validation::header(image.data(), image.size(), "another_project", "0.9.0"));
    EXPECT_TRUE(
        !local_ota_validation::header(image.data(), image.size(), "led_controller", "0.9.1"));
    image[32] = 0;
    EXPECT_TRUE(
        !local_ota_validation::header(image.data(), image.size(), "led_controller", "0.9.0"));
    image[32] = 0x32;
    std::memset(image.data() + 48, 'x', 32);
    EXPECT_TRUE(
        !local_ota_validation::header(image.data(), image.size(), "led_controller", "0.9.0"));
}
void testLocalOtaButtonGesture() noexcept {
    ButtonGesture gesture(10000, 40);
    gesture.reset(false, 0);
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 100));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 600));
    EXPECT_EQ(ButtonGesture::Event::short_press, gesture.update(false, 900));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 1000));
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 10999));
    EXPECT_EQ(ButtonGesture::Event::long_press_started, gesture.update(true, 11000));
    EXPECT_EQ(ButtonGesture::Event::long_press_ended, gesture.update(false, 11001));
    gesture.reset(true, 12000);
    EXPECT_EQ(ButtonGesture::Event::none, gesture.update(true, 30000));
}

void testStackModel() noexcept {
    stack_model::Record r{};
    EXPECT_TRUE(r.severity() == stack_model::Level::unknown);
    r.observe(4096, 1024, 10);
    EXPECT_TRUE(r.severity() == stack_model::Level::ok);
    r.observe(4096, 511, 20);
    EXPECT_TRUE(r.severity() == stack_model::Level::warning);
    r.observe(4096, 900, 30);
    EXPECT_EQ(511U, r.minimum);
    EXPECT_EQ(20U, r.minimum_at);
    EXPECT_EQ(30U, r.sampled_at);
    r.observe(4096, 255, 40, true);
    EXPECT_TRUE(r.severity() == stack_model::Level::critical);
    EXPECT_TRUE(r.finished);
    r.observe(4096, 5000, 50);
    EXPECT_EQ(40U, r.sampled_at);
    EXPECT_TRUE(stack_model::level(256) == stack_model::Level::warning);
    EXPECT_TRUE(stack_model::level(512) == stack_model::Level::ok);
    r.observe(4096, 0, 60);
    EXPECT_TRUE(r.severity() == stack_model::Level::critical);
}

void testAutoOtaPolicy() {
    EXPECT_TRUE(auto_ota::newer("0.10.10", "0.10.9"));
    EXPECT_TRUE(auto_ota::newer("1.0.0", "0.99.99"));
    EXPECT_TRUE(!auto_ota::newer("0.10.4", "0.10.5"));
    EXPECT_TRUE(!auto_ota::newer("0.10.5", "0.10.5"));
    for (const char* bad :
         {"v0.10.5", "0.10.5-rc1", "0.010.5", "0.10", "0.10.5.1", "4294967296.0.0", ""})
        EXPECT_TRUE(!auto_ota::newer(bad, "0.0.0"));
    EXPECT_EQ(900U, auto_ota::retrySeconds(1));
    EXPECT_EQ(1800U, auto_ota::retrySeconds(2));
    EXPECT_EQ(21600U, auto_ota::retrySeconds(6));
    EXPECT_EQ(21600U, auto_ota::retrySeconds(100));
    const char* json =
        R"({"schema":1,"project":"led_controller","version":"0.10.5","tag":"v0.10.5","profile":"esp32doit-devkit-v1-ota","filename":"firmware.bin","size":512,"sha256":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"})";
    auto_ota::Manifest result{};
    EXPECT_TRUE(auto_ota::parseManifest(json, std::strlen(json), result));
    EXPECT_EQ(512U, result.size);
    EXPECT_EQ(0x01, result.sha256[0]);
    EXPECT_EQ(0xef, result.sha256[31]);
    EXPECT_TRUE(std::strcmp(result.version.data(), "0.10.5") == 0);
    std::array<char, 2049> modified{};
    auto mutate = [&](const char* find, const char* replacement) {
        const char* position = std::strstr(json, find);
        const auto prefix = static_cast<std::size_t>(position - json);
        std::memcpy(modified.data(), json, prefix);
        std::snprintf(modified.data() + prefix, modified.size() - prefix, "%s%s", replacement,
                      position + std::strlen(find));
        return auto_ota::parseManifest(modified.data(), std::strlen(modified.data()), result);
    };
    EXPECT_TRUE(!mutate("led_controller", "other_project"));
    EXPECT_TRUE(!mutate("v0.10.5", "v0.10.6"));
    EXPECT_TRUE(!mutate("512", "512.5"));
    EXPECT_TRUE(!mutate("512", "999999999"));
    EXPECT_TRUE(!mutate("firmware.bin", "other.bin"));
    EXPECT_TRUE(!mutate("0123456789abcdef", "z123456789abcdef"));
    EXPECT_TRUE(!mutate("\"schema\":1", "\"schema\":1,\"schema\":1"));
    EXPECT_TRUE(!mutate("\"schema\":1", "\"schema\":{\"nested\":1}"));
    EXPECT_TRUE(!mutate("}", "} garbage"));
    EXPECT_TRUE(!auto_ota::parseManifest(json, std::strlen(json) - 1, result));
    EXPECT_TRUE(!auto_ota::parseManifest(json, std::strlen(json) + 1, result));
    EXPECT_TRUE(!auto_ota::parseManifest(json, 2049, result));
}

void testNvramDiagnosticRecovery() {
    NvramDiagnostics data{};
    data.operation = NvramOperation::read_record;
    data.completeOperation(264, true);
    EXPECT_EQ(264, data.last_error);
    EXPECT_EQ(NvramOperation::read_record, data.failed_operation);
    // Backoff and successful preflight must not falsely report full recovery.
    data.completeOperation(0, false);
    EXPECT_EQ(264, data.last_error);
    for (auto stage : {NvramOperation::probe, NvramOperation::pointer, NvramOperation::read_byte}) {
        data.operation = stage;
        data.completeOperation(0, true);
        EXPECT_EQ(264, data.last_error);
        EXPECT_EQ(NvramOperation::read_record, data.failed_operation);
    }
    data.operation = NvramOperation::pointer;
    data.completeOperation(263, true);
    EXPECT_EQ(NvramOperation::pointer, data.failed_operation);
    data.operation = NvramOperation::read_record;
    data.completeOperation(0, true);
    EXPECT_EQ(0, data.last_error);
    EXPECT_EQ(NvramOperation::none, data.failed_operation);
    data.operation = NvramOperation::verify;
    data.completeOperation(265, true);
    EXPECT_EQ(265, data.last_error);
    data.completeOperation(0, true);
    EXPECT_EQ(0, data.last_error);
}

void testLcdAlertRotation() {
    using namespace lcd_alerts;
    Rotation rotation;
    const Mask mask = bit(Alert::local) | bit(Alert::nvram_read) | bit(Alert::wifi);
    EXPECT_TRUE(std::strcmp(rotation.select(mask, 100), "STEROWANIE: BLAD") == 0);
    EXPECT_TRUE(std::strcmp(rotation.select(mask, 102), "STEROWANIE: BLAD") == 0);
    EXPECT_TRUE(std::strcmp(rotation.select(mask, 103), "DS1307: BLAD ODCZYTU") == 0);
    EXPECT_TRUE(std::strcmp(rotation.select(mask, 106), "WIFI: ROZLACZONE") == 0);
    EXPECT_TRUE(std::strcmp(rotation.select(mask, 109), "STEROWANIE: BLAD") == 0);
    // Removing the visible alarm advances immediately; adding alarms does not starve others.
    EXPECT_TRUE(std::strcmp(rotation.select(bit(Alert::wifi), 110), "WIFI: ROZLACZONE") == 0);
    EXPECT_TRUE(rotation.select(0, 111) == nullptr);
    EXPECT_TRUE(std::strcmp(rotation.select(bit(Alert::nvram_write), 112), "NVRAM: BLAD ZAPISU") ==
                0);
    Rotation wrap;
    const auto near_wrap = std::numeric_limits<std::uint32_t>::max() - 1;
    EXPECT_TRUE(std::strcmp(wrap.select(mask, near_wrap), "STEROWANIE: BLAD") == 0);
    EXPECT_TRUE(std::strcmp(wrap.select(mask, 1), "DS1307: BLAD ODCZYTU") == 0);
    for (const auto& text : kText)
        EXPECT_TRUE(std::strlen(text) <= LcdDashboard::kColumnCount);
    Rotation all;
    const Mask every = (Mask{1} << kCount) - 1;
    for (unsigned i = 0; i < kCount; ++i)
        EXPECT_TRUE(std::strcmp(all.select(every, i * 3), kText[i]) == 0);
}

int main() {
    testTerminalUi();
    testLcdAlertRotation();
    testNvramDiagnosticRecovery();
    testAutoOtaPolicy();
    testStackModel();
    testPwmConstraints();
    testPwmNvramMigration();
    testLocalOtaImageHeader();
    testLocalOtaButtonGesture();
    testDebugSession();
    testWebLogRing();
    testDebugOverflowAndRenewal();
    testDebugDiscovery();
    testBacklightNightAndMotion();
    testBacklightTemporaryButtonAndPermanentOff();
    testBacklightOverflowAndConfigRecord();
    testLocalControlMappingAndParsing();
    testLocalControlGroupAndDimming();
    testPirAutomationTimersAndManualPriority();
    testPirAutomationOverflowAndDisable();
    testLocalConfigNvramRecovery();
    testLocalControlDiscovery();
    testMqttSyncMachine();
    testDiscoveryJsonFragmentsAndFailures();
    testFullDiscoveryPayload();
    testPowerFadeDoesNotPublishIntermediateLevels();
    testNecDecoderCommand();
    testNecDecoderRepeatAndInvalidTiming();
    testIrRemoteRoleSelection();
    testIrRemoteTargetAndTransitionSelection();
    testIrRemoteRepeatPolicy();
    testSinglePressAndRelease();
    testBounceShorterThanThreshold();
    testPirActiveHighContactDebounce();
    testHeldButtonAtStartup();
    testTimeCounterOverflow();
    testChannelToggle();
    testBrightnessWhileOff();
    testShortPressGesture();
    testLongPressGesture();
    testGestureHeldAtStartup();
    testGestureTimeOverflow();
    testDimmingFromOff();
    testDimmingAlternatesAtLimits();
    testLinearDutyTransition();
    testDutyTransitionRetarget();
    testDutyTransitionTimeOverflow();
    testStatusIndicatorHeartbeat();
    testStatusIndicatorOta();
    testStatusIndicatorFaultLifecycle();
    testLcdDashboardLayout();
    testLcdDashboardMeasurementField();
    testLcdDashboardMeasurementRotationSkipsUnusedPages();
    testTemperatureModelCrcRomAndScratchpad();
    testIna228ScalingForTenMilliohmShunt();
    testLcdDashboardStatus();
    testLcdDashboardInformationRotation();
    testLcdDashboardNetworkPages();
    testLcdDashboardMqttPage();
    testLcdDashboardNoticeAndFaultPriority();
    testDeviceIdentityUsesNeutralChannelNames();
    testMqttCommandParser();
    testMqttCommandParserRejectsInvalidPayloads();
    testMqttPublishTrackerRetriesOnlyUnpublishedFields();
    testOtaRequestValidation();
    testSecureSettingsRecordLayout();
    testSecureSettingsRecordRejectsInvalidData();
    testSecureSettingsSequenceOrdering();
    testPersistentSettingsRoundTrip();
    testPersistentSettingsEmptyRecordUsesDefaults();
    testPersistentSettingsRejectsEmptyWebVerifier();
    testPersistentSettingsRejectsInvalidTemperatureAssignments();
    testPersistentSettingsRejectsMalformedAndOversizedData();

    if (failure_count != 0U) {
        std::printf("Host tests failed: %u\n", failure_count);
        return 1;
    }

    std::printf("Host tests passed\n");
    return 0;
}
