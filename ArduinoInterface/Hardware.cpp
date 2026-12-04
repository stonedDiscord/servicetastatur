#include "Hardware.h"
#include "LinkProtocol.h"
#if defined(SERVICE_KEYBOARD_AVR_SPI)
#include <avr/interrupt.h>
#include <util/atomic.h>
#endif
#if SERVICE_KEYBOARD_TFT
#include "OpenSmartTft.h"
#else
#include "ShieldKeys.h"
#include <LiquidCrystal.h>
#include <stdio.h>
#endif
#include "VirtualLcd.h"
#include "SerialConsole.h"
#if defined(ARDUINO_ARCH_ESP32)
#include <soc/gpio_struct.h>
#endif

using namespace ServiceKeyboard;
extern volatile bool f_key_pending;
extern volatile uint8_t last_key;

volatile uint16_t linkFrameCount;
volatile uint16_t linkShortFrames;
volatile uint16_t lcdQueueOverflows;
#if defined(SERVICE_KEYBOARD_AVR_SPI)
volatile uint16_t linkPayloadFrames;
volatile uint16_t linkLastFrame;
volatile uint16_t linkCommandFrame[8];
volatile uint16_t linkZeroByteFrames;
volatile uint16_t linkOneByteFrames;
volatile uint8_t linkReply6, linkReply7;
uint16_t linkStatusSeen;
volatile uint8_t linkSent6, linkSent7;
volatile uint16_t linkWriteCollisions;
#endif

namespace {
MachineShiftRegisters machineLink; // accessed only by non-nesting ISRs
#if defined(ARDUINO_ARCH_ESP32)
portMUX_TYPE queueMux = portMUX_INITIALIZER_UNLOCKED;
#endif
constexpr uint8_t queueSize = 64;
volatile uint16_t lcdQueue[queueSize];
volatile uint8_t queueHead;
volatile uint8_t queueTail;
VirtualLcd display;
#if !SERVICE_KEYBOARD_TFT
VirtualKeys keys;
bool keypadDebug;
uint16_t keypadAdc;
uint32_t keypadDebugAt;
LiquidCrystal &physicalLcd()
{
    // Construct after Arduino initializes GPIO/timers, and only with a shield.
    static LiquidCrystal lcd(Board::lcdRsPin, Board::lcdEnablePin,
                             Board::lcdDataPins[0], Board::lcdDataPins[1],
                             Board::lcdDataPins[2], Board::lcdDataPins[3]);
    return lcd;
}
#endif
ConsoleKeys consoleKeys;
ConsoleDisplay consoleDisplay;
const char consoleHelp[] PROGMEM =
    "\r\nService-Tastatur console (115200 baud)\r\n"
    "1 2 3 4 = F1 F2 F3 F4\r\n"
    "W = Hoch / Up   O = OK   A = Links / Left\r\n"
    "S = Runter / Down   D = Rechts / Right\r\n"
    "X = F1+F4   Y = F2+Hoch\r\n"
    "INI = initialize (same as Y)\r\n"
    "Tap: key (180ms). Hold: + then key. Release: 0, space or -.\r\n"
    "Arrows and terminal F1-F4 also work; CR/LF are ignored.\r\n"
    "? help   T toggle ANSI screen   R redraw\r\n"
#if defined(SERVICE_KEYBOARD_AVR_SPI)
    "L SPI link status (SS must be 0)\r\n"
#endif
#if !SERVICE_KEYBOARD_TFT
    "K toggle keypad ADC diagnostics (0..1023)\r\n"
#endif
    "Mode 1=PROFITECH  2=old keyboard  3=no machine\r\n";
const char *helpPosition = consoleHelp;
bool helpPaused;
#if defined(SERVICE_KEYBOARD_AVR_SPI)
bool linkStatusPending;
#endif
#if !SERVICE_KEYBOARD_TFT
ShieldButton stableButton = NoButton;
ShieldButton candidateButton = NoButton;
uint32_t candidateSince;
uint32_t nextRepeat;
uint32_t nextKeySample;
uint32_t overlayUntil;
uint32_t lastLcdWrite;
uint8_t shown[32];
uint8_t scanPosition;
uint8_t cgramPosition;
bool cgramUploading;
int8_t shownCursor = -2;
uint8_t shownControl = 0xff;

#endif

inline void SERVICE_KEYBOARD_ISR_ATTR outputBit() {
#if defined(ARDUINO_ARCH_ESP32)
    // Atomic write-one registers avoid a read/modify/write of other GPIOs.
    if (machineLink.output.high()) GPIO.out_w1ts = uint32_t(1) << Board::outStPin;
    else GPIO.out_w1tc = uint32_t(1) << Board::outStPin;
#elif defined(SERVICE_KEYBOARD_NUCLEO_C542RC)
#if SERVICE_KEYBOARD_TFT
    GPIOC->BSRR = machineLink.output.high() ? (1UL << 0) : (1UL << 16); // PC0
#else
    GPIOA->BSRR = machineLink.output.high() ? (1UL << 1) : (1UL << 17); // PA1
#endif
#elif defined(ARDUINO_UNOR4_MINIMA)
#if SERVICE_KEYBOARD_TFT
    if (machineLink.output.high()) R_PORT1->POSR = 1U << 0; // A5 / P100
    else R_PORT1->PORR = 1U << 0;
#else
    if (machineLink.output.high()) R_PORT0->POSR = 1U << 0; // A1 / P000
    else R_PORT0->PORR = 1U << 0;
#endif
#else
    digitalWrite(Board::outStPin, machineLink.output.high() ? HIGH : LOW);
#endif
}

#if !SERVICE_KEYBOARD_TFT
// Physical bus timing belongs to LiquidCrystal; refresh stays incremental.
void lcdWrite(bool data, uint8_t value)
{
    if (data) physicalLcd().write(value);
    else physicalLcd().command(value);
}

bool overlayActive(uint32_t now)
{
    return int32_t(overlayUntil - now) > 0;
}

void buttonAction(ShieldButton button, uint32_t now)
{
    if (button == UpButton || button == DownButton) {
        keys.choose(button == DownButton);
        overlayUntil = now + 900;
    } else if (button == LeftButton || button == RightButton) {
        display.scroll(button == RightButton);
        overlayUntil = 0;
    }
}

void pollKeys(uint32_t now)
{
    if (int32_t(now - nextKeySample) < 0) return;
    nextKeySample = now + 5;
#if defined(ARDUINO_ARCH_ESP32)
    // Use measurements from this board, not another MCU's example ranges.
    const uint16_t adc = analogRead(Board::keyPin);
    uint16_t millivolts = 0;
    const bool wideSample = adc >= 946;
    if (wideSample) {
        // Resolve the saturated Select/idle states on every keypad poll.
        analogSetPinAttenuation(Board::keyPin, ADC_11db);
        analogRead(Board::keyPin);
        millivolts = analogReadMilliVolts(Board::keyPin);
        analogSetPinAttenuation(Board::keyPin, ADC_0db);
        analogRead(Board::keyPin);
    }
    const ShieldButton sample = decodeMeasuredEsp32Button(adc, millivolts);
#else
    const uint16_t adc = analogRead(Board::keyPin);
    const ShieldButton sample = decodeShieldExampleButton(adc, SERVICE_KEYBOARD_SELECT_ADC_MAX);
#endif
    keypadAdc = adc;
    if (sample != candidateButton) {
        candidateButton = sample;
        candidateSince = now;
    }
    if (sample != stableButton && uint32_t(now - candidateSince) >= Board::debounceMs) {
        stableButton = sample;
        buttonAction(sample, now);
        nextRepeat = now + 500;
        if (sample == SelectButton) overlayUntil = 0;
    } else if (sample == stableButton && sample != NoButton && sample != SelectButton
               && int32_t(now - nextRepeat) >= 0) {
        buttonAction(sample, now);
        nextRepeat = now + 160;
    }
}

uint8_t overlayChar(uint8_t pos)
{
    static const char names[11][9] PROGMEM = {
        "F1", "F2", "F3", "F4", "Hoch", "OK", "Links", "Runter", "Rechts",
        "F1+F4", "F2+Hoch"
    };
    static const char prefix[] PROGMEM = "Taste: ";
    if (pos < 7) return pgm_read_byte(&prefix[pos]);
    return pgm_read_byte(&names[keys.selected][pos - 7]);
}

void refreshDisplay(uint32_t now)
{
    if (uint32_t(micros() - lastLcdWrite) < Board::lcdStepUs) return;
    const bool overlay = overlayActive(now);
    if (display.cgramDirty) {
        // Restart after a model change so early rows cannot retain an obsolete
        // value after the last write in a CGRAM burst.
        display.cgramDirty = false;
        cgramPosition = 0;
        cgramUploading = true;
    }
    if (cgramUploading) {
        // Upload at most one CGRAM row per call. Leave serial interrupts enabled.
        lcdWrite(false, 0x40 | cgramPosition);
        lcdWrite(true, display.cgram[cgramPosition]);
        if (++cgramPosition == 64) {
            cgramPosition = 0;
            cgramUploading = false;
        }
        shownCursor = -2;
    } else {
        for (uint8_t i = 0; i < 32; ++i) {
            const uint8_t pos = scanPosition;
            scanPosition = (scanPosition + 1) & 31;
            uint8_t value = overlay && pos < 16 ? overlayChar(pos) : display.visible(pos >> 4, pos & 15);
            if (overlay && pos < 16 && value == 0) value = ' ';
            if (shown[pos] == value) continue;
            shown[pos] = value;
            lcdWrite(false, 0x80 | ((pos >= 16) ? 0x40 | (pos & 15) : pos));
            lcdWrite(true, value);
            shownCursor = -2;
            lastLcdWrite = micros();
            return;
        }
        const int8_t cursor = overlay ? -1 : display.visibleCursor();
        const uint8_t control = 0x0c | ((cursor >= 0) ? display.displayControl & 3 : 0);
        if (shownControl != control) {
            lcdWrite(false, control);
            shownControl = control;
        }
        if (cursor >= 0 && cursor != shownCursor) {
            lcdWrite(false, 0x80 | ((cursor >= 16) ? 0x40 | (cursor & 15) : cursor));
        }
        shownCursor = cursor;
    }
    lastLcdWrite = micros();
}

#endif

void serviceConsole(uint32_t now)
{
    for (uint8_t n = 0; n < 16 && Serial.available(); ++n) {
        const uint8_t c = Serial.read();
#if defined(SERVICE_KEYBOARD_AVR_SPI)
        if (c == 'l' || c == 'L') {
            linkStatusPending = true;
            continue;
        }
#endif
#if !SERVICE_KEYBOARD_TFT
        if (c == 'k' || c == 'K') {
            keypadDebug = !keypadDebug;
            if (!keypadDebug) consoleDisplay.redraw();
            continue;
        }
#endif
        if (helpPaused && c != '\r' && c != '\n') {
            helpPaused = false;
            consoleDisplay.redraw();
        }
        switch (consoleKeys.input(c, now)) {
        case ConsoleKeys::Help:
            helpPosition = consoleHelp;
            helpPaused = consoleDisplay.terminal;
            consoleDisplay.redraw();
            break;
        case ConsoleKeys::Redraw: consoleDisplay.redraw(); break;
        case ConsoleKeys::ToggleTerminal: consoleDisplay.toggle(); break;
        default: break;
        }
    }
    consoleKeys.tick(now);
#if defined(SERVICE_KEYBOARD_AVR_SPI)
    if (linkStatusPending && !consoleDisplay.busy() && !helpPosition) {
        uint16_t frames, shortFrames, payload, wire, commands[8], zero, one, overflow;
        uint8_t received[8];
        uint8_t pins, control;
        ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
            frames = linkFrameCount;
            shortFrames = linkShortFrames;
            payload = linkPayloadFrames;
            wire = linkLastFrame;
            pins = PINB;
            control = SPCR;
            zero = linkZeroByteFrames;
            one = linkOneByteFrames;
            overflow = lcdQueueOverflows;
        }
        for (uint8_t i = 0; i < 8; ++i) {
            ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { commands[i] = linkCommandFrame[i]; }
            received[i] = gsg_rx[i];
        }
        consoleDisplay.length = snprintf(consoleDisplay.frame, sizeof(consoleDisplay.frame),
            "\r\nSPI SS=%u SPCR=%02X frames=%u short=%u payload_nonzero=%u wire=%04X\r\nCMD %04X %04X %04X %04X %04X %04X %04X %04X\r\nRX %02X %02X %02X %02X %02X %02X %02X %02X\r\nbytes0=%u bytes1=%u overflow=%u TX=%02X/%02X sent=%02X/%02X seen=%04X OR=%02X/%02X WCOL=%u\r\n",
            !!(pins & _BV(PB2)), control, frames, shortFrames, payload, wire,
            commands[0], commands[1], commands[2], commands[3], commands[4], commands[5], commands[6], commands[7],
            received[0], received[1], received[2], received[3], received[4], received[5], received[6], received[7], zero, one, overflow,
            gsg_tx[0], gsg_tx[1], linkReply7, linkReply6, linkStatusSeen,
            linkSent7, linkSent6, linkWriteCollisions);
        consoleDisplay.sent = 0;
        linkStatusPending = false;
    }
#endif
    if (!helpPosition && !helpPaused
#if !SERVICE_KEYBOARD_TFT
        && !keypadDebug
#endif
    )
        consoleDisplay.update(display, machine_mode, hardware_key(), now);
#if !SERVICE_KEYBOARD_TFT
    if (keypadDebug && !consoleDisplay.busy() && !helpPosition &&
        uint32_t(now - keypadDebugAt) >= 250) {
        char line[64];
        const int length = snprintf(line, sizeof(line),
            "\r\nADC=%u button=%u key=%u selectMax=%u\r\n",
            unsigned(keypadAdc), unsigned(stableButton), unsigned(hardware_key()),
            unsigned(SERVICE_KEYBOARD_SELECT_ADC_MAX));
        if (length > 0 && length < int(sizeof(line)) && Serial.availableForWrite() >= length) {
            Serial.write(reinterpret_cast<const uint8_t *>(line), length);
            keypadDebugAt = now;
        }
    }
#endif
    // Never call a blocking Serial.print: only fill space already in the UART
    // transmit ring and keep each service call short for key/LCD processing.
    for (uint8_t n = 0; n < 16 && Serial.availableForWrite() > 0; ++n) {
        if (consoleDisplay.busy()) {
            Serial.write(consoleDisplay.frame[consoleDisplay.sent++]);
        } else if (helpPosition) {
            const uint8_t c = pgm_read_byte(helpPosition++);
            if (!c) { helpPosition = nullptr; break; }
            Serial.write(c);
        } else break;
    }
}
} // namespace

#if defined(SERVICE_KEYBOARD_AVR_SPI)
namespace {
volatile uint16_t spiFrame;
volatile uint8_t spiBytes;
volatile uint16_t spiFrames[32];
volatile uint8_t spiHead, spiTail;

inline __attribute__((always_inline)) void spiReceiveByte()
{
    const uint8_t value = SPDR; // SPSR must have been read first to clear SPIF.
    SPDR = 0; // U13 shifts zeros after the reply byte.
    spiFrame = uint16_t((spiFrame << 8) | value);
    if (spiBytes != 255) ++spiBytes;
}
}

ISR(SPI_STC_vect)
{
    (void)SPSR; // SPIF is cleared automatically on vector entry.
    spiReceiveByte();
}

ISR(INT0_vect)
{
    // INT0 has priority over SPI_STC: drain a just-completed byte first.
    if (SPSR & _BV(SPIF)) spiReceiveByte();
    const uint16_t frame = spiFrame;
    const uint8_t cmd = (frame >> 12) & 7;
    uint8_t reply = 0;
    bool loadReply = false;
    if (cmd == 5) { reply = 0x30; loadReply = true; }
    else if (machine_mode != 1) {
        if (cmd == 6) { reply = gsg_tx[1]; loadReply = true; }
        else if (cmd == 7) { reply = gsg_tx[0]; loadReply = true; }
    } else {
        if (cmd < 5) { reply = gsg_tx[cmd]; loadReply = true; }
        else if (cmd == 7 && f_key_pending) { reply = last_key | 0x80; loadReply = true; }
    }
    // EnST is a shift-register latch, not SPI SS. Reset SPI's byte phase
    // here so a partial idle transfer cannot reject the reply with WCOL.
    if (loadReply) {
        const uint8_t control = SPCR;
        SPCR = 0;
        (void)SPSR;
        (void)SPDR;
        SPCR = control;
        SPDR = reply;
        if (SPSR & _BV(WCOL)) ++linkWriteCollisions;
        if (cmd == 6) linkSent6 |= reply;
        if (cmd == 7) linkSent7 |= reply;
        if (cmd == 6) linkReply6 = reply;
        if (cmd == 7) linkReply7 = reply;
    }
    const uint8_t next = (spiHead + 1) & 31;
    if (next != spiTail) {
        spiFrames[spiHead] = frame;
        spiHead = next;
    } else ++lcdQueueOverflows;
    if (spiBytes < 2) ++linkShortFrames;
    if (spiBytes == 0) ++linkZeroByteFrames;
    if (spiBytes == 1) ++linkOneByteFrames;
    spiBytes = 0;
    ++linkFrameCount;
}

static void serviceSpiFrames()
{
    for (uint8_t i = 0; i < 32 && spiTail != spiHead; ++i) {
    const uint16_t frame = spiFrames[spiTail];
    spiTail = (spiTail + 1) & 31;
    linkLastFrame = frame;
    linkCommandFrame[(frame >> 12) & 7] = frame;
    // Only payload bits count here; command/address bits can be nonzero
    // while an uninitialized machine is sending no payload.
    if (frame & 0x0ff0) ++linkPayloadFrames;
    uint8_t reply;
    firmware_receive(frameGsg4(frame), frameGsg5(frame), reply);
    if (((frame >> 12) & 7) == 7)
        linkStatusSeen |= uint16_t(1) << (gsg_rx[7] & 15);
    }
}
#else
// ClockIn rising edge clocks both 4094s and U13, whose Q7 changes after the
// edge. The machine samples the previously presented bit at that edge.
static void SERVICE_KEYBOARD_ISR_ATTR clockInterrupt()
{
#if !defined(ARDUINO_ARCH_ESP32)
    const uint32_t interruptState = __get_PRIMASK();
    __disable_irq();
#endif
#if defined(ARDUINO_ARCH_ESP32)
#if SERVICE_KEYBOARD_TFT
    machineLink.clock(GPIO.in & (uint32_t(1) << Board::inStPin));
#else
    machineLink.clock(GPIO.in1.val & (uint32_t(1) << (Board::inStPin - 32)));
#endif
#elif defined(SERVICE_KEYBOARD_NUCLEO_C542RC)
#if SERVICE_KEYBOARD_TFT
    machineLink.clock(GPIOA->IDR & (1UL << 6)); // PA6
#else
    machineLink.clock(GPIOC->IDR & (1UL << 5)); // PC5
#endif
#elif defined(ARDUINO_UNOR4_MINIMA)
#if SERVICE_KEYBOARD_TFT
    machineLink.clock(R_PORT1->PIDR & (1U << 10)); // D12 / P110
#else
    machineLink.clock(R_PORT1->PIDR & (1U << 1)); // A4 / P101
#endif
#else
    machineLink.clock(digitalRead(Board::inStPin) == HIGH);
#endif
    outputBit();
#if !defined(ARDUINO_ARCH_ESP32)
    __set_PRIMASK(interruptState);
#endif
}

static void SERVICE_KEYBOARD_ISR_ATTR enableInterrupt()
{
#if !defined(ARDUINO_ARCH_ESP32)
    // The machine handlers share state and must not nest on ARM.
    const uint32_t interruptState = __get_PRIMASK();
    __disable_irq();
#endif
    uint16_t frame;
    if (!machineLink.input.latch(frame)) ++linkShortFrames;
    ++linkFrameCount;
    // Even a short transfer latches the physical register contents. A reply
    // write pulses U13 /PL; commands without a write must not reload U13.
    uint8_t reply;
    if (firmware_receive(frameGsg4(frame), frameGsg5(frame), reply))
        machineLink.output.load(reply);
    outputBit();
#if !defined(ARDUINO_ARCH_ESP32)
    __set_PRIMASK(interruptState);
#endif
}

#endif // SERVICE_KEYBOARD_AVR_SPI

#if defined(SERVICE_KEYBOARD_AVR_SPI)
void hardware_initialization_level(bool active)
{
    static uint8_t savedControl, savedInterruptMask;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        if (active) {
            savedControl = SPCR;
            savedInterruptMask = EIMSK;
            EIMSK &= ~_BV(INT0);
            // Release MISO from SPI so its GPIO latch can hold a constant
            // high level through every incoming clock and enable pulse.
            SPCR = 0;
            PORTB |= _BV(PB4);
        } else {
            PORTB &= ~_BV(PB4);
            spiFrame = 0;
            spiBytes = 0;
            (void)SPSR;
            (void)SPDR;
            SPDR = 0;
            SPCR = savedControl;
            EIFR = _BV(INTF0);
            EIMSK = savedInterruptMask;
        }
    }
}
#endif

void SERVICE_KEYBOARD_ISR_ATTR hardware_lcd_enqueue_isr(bool data, uint8_t value)
{
#if defined(ARDUINO_ARCH_ESP32)
    portENTER_CRITICAL_ISR(&queueMux);
#endif
    const uint8_t next = (queueHead + 1) & (queueSize - 1);
    if (next == queueTail) {
        ++lcdQueueOverflows;
    } else {
        lcdQueue[queueHead] = uint16_t(value) | (data ? 0x100 : 0);
        queueHead = next;
    }
#if defined(ARDUINO_ARCH_ESP32)
    portEXIT_CRITICAL_ISR(&queueMux);
#endif
}

void hardware_begin()
{
    Serial.begin(115200);
#if !defined(SERVICE_KEYBOARD_AVR_SPI)
    analogReadResolution(10); // retain the LCD1602 ladder's 0..1023 thresholds
#endif
#if defined(ARDUINO_ARCH_ESP32)
    analogSetAttenuation(ADC_11db);
    // GPIO34..39 do not provide internal pull-ups.
    const auto inputMode = SERVICE_KEYBOARD_TFT ? INPUT_PULLUP : INPUT;
#else
    const auto inputMode = INPUT_PULLUP;
#endif
    pinMode(Board::inStPin, inputMode);
    pinMode(Board::clockPin, inputMode);
    pinMode(Board::enablePin, inputMode);
    digitalWrite(Board::outStPin, LOW);
    pinMode(Board::outStPin, OUTPUT);
#if SERVICE_KEYBOARD_TFT
    if (Board::shieldEnabled) Tft::begin();
#else
    // The six-pin constructor leaves the shield's D10 backlight untouched.
    if (Board::shieldEnabled) {
        physicalLcd().begin(16, 2);
#if defined(ARDUINO_ARCH_ESP32)
        if (Board::keypadEnabled) {
            pinMode(Board::keyPin, INPUT);
            analogSetPinAttenuation(Board::keyPin, ADC_0db);
        }
#endif
    }
    memset(shown, 0xff, sizeof(shown));
#endif
    // Interrupts are enabled by firmware_begin after all protocol state is reset.
}

void hardware_link_begin()
{
#if defined(SERVICE_KEYBOARD_AVR_SPI)
    const uint8_t savedSreg = SREG;
    cli();
    SPCR = 0;
    spiFrame = 0;
    spiBytes = 0;
    // SS is not EnST: externally hold D10 low across bytes and strobes.
    // Disconnect any shield backlight circuit from D10 before grounding it.
    pinMode(10, INPUT);
    digitalWrite(10, LOW);
    (void)SPSR;
    (void)SPDR;
    SPDR = 0;
    // Mode 2 matches U13: change MISO on rising edges, sample on falling.
    SPCR = _BV(SPE) | _BV(SPIE) | _BV(CPOL);
    EICRA = (EICRA & ~(_BV(ISC00) | _BV(ISC01))) | _BV(ISC00) | _BV(ISC01);
    EIFR = _BV(INTF0);
    EIMSK |= _BV(INT0);
    SREG = savedSreg;
#else
    detachInterrupt(digitalPinToInterrupt(Board::clockPin));
    detachInterrupt(digitalPinToInterrupt(Board::enablePin));
    machineLink = MachineShiftRegisters();
    outputBit();
    // ESP32 dispatches both handlers on the Arduino loop core. ARM handlers
    // use interrupt masking to serialize access to the shift registers.
    attachInterrupt(digitalPinToInterrupt(Board::clockPin), clockInterrupt, RISING);
    attachInterrupt(digitalPinToInterrupt(Board::enablePin), enableInterrupt, RISING);
#endif
}

void hardware_service()
{
#if defined(SERVICE_KEYBOARD_AVR_SPI)
    serviceSpiFrames();
#endif
    // A single producer (machine ISR), single consumer (foreground) queue.
    // queueHead is published only after its entire 16-bit slot is written.
    for (uint8_t n = 0; n < queueSize; ++n) {
#if defined(ARDUINO_ARCH_ESP32)
        portENTER_CRITICAL(&queueMux);
        const bool empty = queueTail == queueHead;
        const uint16_t item = empty ? 0 : lcdQueue[queueTail];
        if (!empty) queueTail = (queueTail + 1) & (queueSize - 1);
        portEXIT_CRITICAL(&queueMux);
        if (empty) break;
#else
        if (queueTail == queueHead) break;
        const uint16_t item = lcdQueue[queueTail];
        queueTail = (queueTail + 1) & (queueSize - 1);
#endif
        if (item & 0x100) display.data(item);
        else display.command(item);
    }
    const uint32_t now = millis();
#if SERVICE_KEYBOARD_TFT
    if (Board::shieldEnabled && Board::touchEnabled) Tft::poll(display, now);
#else
    if (Board::keypadEnabled) pollKeys(now);
#endif
    serviceConsole(now);
#if SERVICE_KEYBOARD_TFT
    if (Board::shieldEnabled) Tft::refresh(display, now);
#else
    if (Board::shieldEnabled) refreshDisplay(now);
#endif
#if defined(ARDUINO_ARCH_ESP32)
    // Menu handlers may stay in their own loops; allow FreeRTOS idle tasks to
    // run there as well as in loop(), so the task watchdog stays serviced.
    static uint32_t lastYield;
    if (uint32_t(now - lastYield) >= 5) {
        lastYield = now;
        delay(1);
    }
#endif
}

uint8_t hardware_key() {
#if SERVICE_KEYBOARD_TFT
    return consoleKeys.key() ? consoleKeys.key() : Tft::key();
#else
    return consoleKeys.key() ? consoleKeys.key() : keys.held(stableButton);
#endif
}

void hardware_lcd_command(uint8_t command)
{
    hardware_service();
    display.command(command);
}

void hardware_lcd_data(uint8_t value)
{
    display.data(value);
}

uint8_t hardware_lcd_address() { return display.address & 0x7f; }
uint32_t hardware_millis() { return millis(); }

void hardware_pause(uint16_t ticks)
{
    const uint32_t start = micros();
    const uint32_t duration = uint32_t(ticks) * Board::delayTickUs;
    do { hardware_service(); } while (uint32_t(micros() - start) < duration);
}
