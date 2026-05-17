/*
 * BIOMETRIC PASSWORD MANAGER v2.0
 * STM32F103C8T6 + R503 + EEPROM 24LC128
 * 72 MHz (HSE 8MHz × PLL×9), USB = 48 MHz
 */

#include <Arduino.h>
#include <string.h>
#include <stdlib.h>
enum State {
  ST_INIT = 0x0,
  ST_SELF_TEST,
  ST_CHECK_FIRST_RUN,
  ST_ENROLL_MODE,
  ST_LOCKED,
  ST_WAIT_AUTH,
  ST_TEMP_BLOCK,
  ST_HARD_BLOCK,
  ST_SESSION_ACTIVE,
  ST_PROCESS_CMD,
  ST_HID_OUTPUT,
  ST_SESSION_TIMEOUT,
  ST_FACTORY_RESET,
  ST_ERROR_STATE
};
// ========== КОНФИГУРАЦИЯ ==========
#define USE_COMPIM 1
#define SIMULATION_MODE 1
#define USB_POWER_PIN PA8
#define ENTROPY_PIN PA4
#define BTN_PIN PA0
#define EEPROM_I2C_ADDR 0x50
#define KEY_TAB 0x2B
#define KEY_ENTER 0x28
// EEPROM layout
#define FIRST_RUN_ADDR 0x0000
#define ATTEMPT_ADDR 0x0001
#define BLOCK_TIME_ADDR 0x0002
#define RECORDS_START 0x0080

#define RECORD_SIZE 67
#define DATA_SIZE 48
#define SERVICE_SIZE 16
#define LOGIN_SIZE 16
#define PASS_SIZE 16
#define MAX_RECORDS 100
#if SIMULATION_MODE
#define CONTROL_PRINT(...) SerialPC.print(__VA_ARGS__)
#define CONTROL_PRINTLN(...) transport_writeln(__VA_ARGS__)
#else
void usbControlSend(const char* msg);  // прототип
#endif
#define RECORD_MARKER_VALID 0xAA
#define RECORD_MARKER_EMPTY 0x00
#define ENROLLED_MARKER 0xAA
#define MAX_ATTEMPT 5
#define MAX_BLOCK_TIME 3

unsigned long errorStart = 0;
bool hardBlockNotified = false;
bool errorTimerActive = false;

// Flash — мастер-ключ
#define FLASH_KEY_ADDR ((uint32_t)0x0800FC00)
#define FLASH_KEY_MAGIC ((uint32_t)0xDEADBEEF)

// R503
#define R503_HEADER_H 0xEF
#define R503_HEADER_L 0x01
#define R503_PKT_CMD 0x01
#define R503_PKT_ACK 0x07
#define R503_CMD_AUTOENROLL 0x31
#define R503_CMD_AUTOIDENTIFY 0x32
#define R503_CMD_EMPTY 0x0D
#define R503_CMD_HANDSHAKE 0x40
#define R503_CMD_CHECKSENSOR 0x36
#define R503_OK 0x00
#define R503_BUF_SIZE 64
bool authInProgress = false;
unsigned long authStart = 0;
const unsigned long AUTH_TIMEOUT = 10000UL;
// Таймауты (увеличены незначительно — 72МГц быстрее)
#if USE_COMPIM
#define R503_TIMEOUT_HANDSHAKE 60000UL
#define R503_TIMEOUT_CHECKSENSOR 60000UL
#define R503_TIMEOUT_AUTOENROLL 120000UL
#define R503_TIMEOUT_AUTOIDENTIFY 90000UL
#define R503_TIMEOUT_EMPTY 60000UL
#else
#define R503_TIMEOUT_HANDSHAKE 3000UL
#define R503_TIMEOUT_CHECKSENSOR 3000UL
#define R503_TIMEOUT_AUTOENROLL 15000UL
#define R503_TIMEOUT_AUTOIDENTIFY 10000UL
#define R503_TIMEOUT_EMPTY 3000UL
#endif

#define BTN_DEBOUNCE_MS 50UL
#define BTN_LONG_PRESS_MS 3000UL
int transport_read() {
#if USE_COMPIM
  return uart1_read();
#else
  return usb_read();                   // реализуешь позже
#endif
}


uint16_t crc16_ccitt(const uint8_t* data, uint16_t len) {
  uint16_t crc = 0xFFFF;

  for (uint16_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (uint8_t j = 0; j < 8; j++) {
      if (crc & 0x8000)
        crc = (crc << 1) ^ 0x1021;
      else
        crc <<= 1;
    }
  }
  return crc;
}
// ========== СОСТОЯНИЯ ==========

State lastLoggedState = (State)255;
State currentState = ST_INIT;

static uint8_t r503Buf[R503_BUF_SIZE];
static uint8_t r503BufIdx = 0;

// ========== ЛОГИРОВАНИЕ ==========
HardwareSerial SerialPC(USART1);
HardwareSerial SerialSensor(USART2);
void transport_write(const char* s) {
#if USE_COMPIM
  SerialPC.print(s);
#else
  usbControlSend(s);
#endif
}

void transport_writeln(const char* s) {
#if USE_COMPIM
  SerialPC.println(s);
#else
  usbControlSend(s);
#endif
}
void logInfo(const char* msg) {
  SerialPC.print("[INFO] ");
  transport_writeln(msg);
}
void logError(const char* msg) {
  SerialPC.print("[ERROR] ");
  transport_writeln(msg);
}
void logState(const char* s) {
  SerialPC.print("[STATE] ");
  transport_writeln(s);
}

// ========== ТАКТИРОВАНИЕ 72 МГц ==========
// HSE 8 МГц → PLL×9 = 72 МГц SYSCLK
// APB1 = 36 МГц (/2), APB2 = 72 МГц (/1)
// USB = 72/1.5 = 48 МГц ✓
// Flash latency = 2 wait states (72 МГц > 48 МГц)
extern "C" void SystemClock_Config(void) {
  RCC_OscInitTypeDef osc = {};
  RCC_ClkInitTypeDef clk = {};

  // Включаем HSE и настраиваем PLL: источник HSE, множитель 9
  osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  osc.HSEState = RCC_HSE_ON;
  osc.PLL.PLLState = RCC_PLL_ON;
  osc.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  osc.PLL.PLLMUL = RCC_PLL_MUL9;  // 8 × 9 = 72 МГц

  if (HAL_RCC_OscConfig(&osc) != HAL_OK) {
    // Fallback — остаёмся на HSI
    return;
  }

  // Делители шин
  clk.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
  clk.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;  // SYSCLK от PLL
  clk.AHBCLKDivider = RCC_SYSCLK_DIV1;         // HCLK  = 72 МГц
  clk.APB1CLKDivider = RCC_HCLK_DIV2;          // APB1  = 36 МГц (макс 36)
  clk.APB2CLKDivider = RCC_HCLK_DIV1;          // APB2  = 72 МГц

  // 2 wait states обязательны для 48 МГц < F ≤ 72 МГц
  if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_2) != HAL_OK) {
    return;
  }

  // USB предделитель: 72/1.5 = 48 МГц
  __HAL_RCC_USB_CONFIG(RCC_USBCLKSOURCE_PLL_DIV1_5);

  SystemCoreClock = 72000000UL;
}

// ========== UART ==========
int uart1_read() {
  uint32_t sr = USART1->SR;
  if (sr & USART_SR_RXNE) return (uint8_t)(USART1->DR & 0xFF);
  if (sr & (USART_SR_ORE | USART_SR_FE | USART_SR_NE)) {
    volatile uint32_t d = USART1->DR;
    (void)d;
  }
  return -1;
}

int uart2_read() {
  uint32_t sr = USART2->SR;
  if (sr & USART_SR_RXNE) return (uint8_t)(USART2->DR & 0xFF);
  if (sr & (USART_SR_ORE | USART_SR_FE | USART_SR_NE)) {
    volatile uint32_t d = USART2->DR;
    (void)d;
  }
  return -1;
}

void uart2_write(uint8_t b) {
  while (!(USART2->SR & USART_SR_TXE))
    ;
  USART2->DR = b;
}

// ========== FLASH ==========
bool flashErasePage(uint32_t addr) {
  logInfo("Erasing flash page");
  HAL_FLASH_Unlock();
  FLASH_EraseInitTypeDef e;
  e.TypeErase = FLASH_TYPEERASE_PAGES;
  e.PageAddress = addr;
  e.NbPages = 1;
  uint32_t pageError = 0;
  HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&e, &pageError);
  HAL_FLASH_Lock();
  if (st != HAL_OK) {
    SerialPC.print("[ERROR] Flash erase: 0x");
    char errBuf[16];
    snprintf(errBuf, sizeof(errBuf), "0x%lX", HAL_FLASH_GetError());
    transport_writeln(errBuf);
    return false;
  }
  return true;
}

bool flashWriteHalfWord(uint32_t addr, uint16_t data) {
  HAL_FLASH_Unlock();
  HAL_StatusTypeDef st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_HALFWORD, addr, data);
  HAL_FLASH_Lock();
  if (st != HAL_OK) {
    SerialPC.print("[ERROR] Flash write: 0x");
    char errBuf[16];
    snprintf(errBuf, sizeof(errBuf), "0x%lX", HAL_FLASH_GetError());
    transport_writeln(errBuf);
    return false;
  }
  return true;
}

bool flashWriteBlock(uint32_t addr, const uint8_t* data, uint32_t len) {
  for (uint32_t i = 0; i < len; i += 2) {
    uint16_t hw = (uint16_t)data[i];
    if (i + 1 < len) hw |= ((uint16_t)data[i + 1] << 8);
    else hw |= 0xFF00;
    if (!flashWriteHalfWord(addr + i, hw)) return false;
  }
  return true;
}

void flashReadBlock(uint32_t addr, uint8_t* buf, uint32_t len) {
  for (uint32_t i = 0; i < len; i++)
    buf[i] = *(__IO uint8_t*)(addr + i);
}

bool flashKeyExists() {
  uint32_t magic;
  flashReadBlock(FLASH_KEY_ADDR, (uint8_t*)&magic, 4);
  return (magic == FLASH_KEY_MAGIC);
}

// ========== SOFTWARE I2C ==========
// При 72 МГц delayMicroseconds работает корректно через SysTick
// I2C_DELAY_US=50 → ~10 кГц SCL — надёжно для Proteus
#define I2C_DELAY_US 50

void i2cSetupPins() {
  RCC->APB2ENR |= RCC_APB2ENR_IOPBEN;
  GPIOB->CRL &= ~(0xFFUL << 24);
  GPIOB->CRL |= (0x6UL << 24) | (0x6UL << 28);
  GPIOB->ODR |= (1UL << 6) | (1UL << 7);
  delay(10);
}

inline void sclLow() {
  GPIOB->ODR &= ~(1UL << 6);
}
inline void sclHigh() {
  GPIOB->ODR |= (1UL << 6);
}
inline void sdaLow() {
  GPIOB->ODR &= ~(1UL << 7);
}
inline void sdaHigh() {
  GPIOB->ODR |= (1UL << 7);
}
inline bool sdaRead() {
  return (GPIOB->IDR & (1UL << 7)) != 0;
}
inline bool sclRead() {
  return (GPIOB->IDR & (1UL << 6)) != 0;
}
void i2cDelay() {
  delayMicroseconds(I2C_DELAY_US);
}

void i2cBusRecovery() {
  sdaHigh();
  for (int i = 0; i < 9; i++) {
    sclLow();
    i2cDelay();
    sclHigh();
    i2cDelay();
  }
  sdaLow();
  i2cDelay();
  sclHigh();
  i2cDelay();
  sdaHigh();
  delay(2);
}

void i2cInit() {
  i2cSetupPins();
  i2cBusRecovery();
}

bool i2cStart() {
  sdaHigh();
  sclHigh();
  i2cDelay();
  if (!sclRead() || !sdaRead()) {
    i2cBusRecovery();
    return false;
  }
  sdaLow();
  i2cDelay();
  sclLow();
  i2cDelay();
  return true;
}

bool i2cRepeatedStart() {
  sdaHigh();
  i2cDelay();
  sclHigh();
  i2cDelay();
  if (!sclRead() || !sdaRead()) return false;
  sdaLow();
  i2cDelay();
  sclLow();
  i2cDelay();
  return true;
}

void i2cStop() {
  sdaLow();
  i2cDelay();
  sclHigh();
  i2cDelay();
  sdaHigh();
  i2cDelay();
}

bool i2cWriteByte(uint8_t data) {
  for (int i = 7; i >= 0; i--) {
    if (data & (1 << i)) sdaHigh();
    else sdaLow();
    i2cDelay();
    sclHigh();
    i2cDelay();
    sclLow();
    i2cDelay();
  }
  sdaHigh();
  i2cDelay();
  sclHigh();
  i2cDelay();
  bool ack = !sdaRead();
  sclLow();
  i2cDelay();
  return ack;
}

uint8_t i2cReadByte(bool sendAck) {
  uint8_t byte = 0;
  sdaHigh();
  i2cDelay();
  for (int i = 7; i >= 0; i--) {
    sclHigh();
    i2cDelay();
    if (sdaRead()) byte |= (1 << i);
    sclLow();
    i2cDelay();
  }
  if (sendAck) sdaLow();
  else sdaHigh();
  i2cDelay();
  sclHigh();
  i2cDelay();
  sclLow();
  i2cDelay();
  sdaHigh();
  i2cDelay();
  return byte;
}

// ========== EEPROM 24LC128 ==========
bool eepromPresent() {
  if (!i2cStart()) return false;
  bool ack = i2cWriteByte(EEPROM_I2C_ADDR << 1);
  i2cStop();
  return ack;
}

void eepromWaitReady() {
  delay(5);
}

uint8_t eepromReadByte(uint16_t addr) {
  if (!i2cStart()) return 0xFF;
  if (!i2cWriteByte(EEPROM_I2C_ADDR << 1)) {
    i2cStop();
    return 0xFF;
  }
  if (!i2cWriteByte(addr >> 8)) {
    i2cStop();
    return 0xFF;
  }
  if (!i2cWriteByte(addr & 0xFF)) {
    i2cStop();
    return 0xFF;
  }
  if (!i2cRepeatedStart()) {
    i2cStop();
    return 0xFF;
  }
  if (!i2cWriteByte((EEPROM_I2C_ADDR << 1) | 1)) {
    i2cStop();
    return 0xFF;
  }
  uint8_t d = i2cReadByte(false);
  i2cStop();
  return d;
}

void eepromReadBlock(uint16_t addr, uint8_t* buf, uint8_t len) {
  if (!i2cStart()) return;
  if (!i2cWriteByte(EEPROM_I2C_ADDR << 1)) {
    i2cStop();
    return;
  }
  if (!i2cWriteByte(addr >> 8)) {
    i2cStop();
    return;
  }
  if (!i2cWriteByte(addr & 0xFF)) {
    i2cStop();
    return;
  }
  if (!i2cRepeatedStart()) {
    i2cStop();
    return;
  }
  if (!i2cWriteByte((EEPROM_I2C_ADDR << 1) | 1)) {
    i2cStop();
    return;
  }
  for (uint8_t i = 0; i < len; i++) buf[i] = i2cReadByte(i < len - 1);
  i2cStop();
}

bool eepromWriteByte(uint16_t addr, uint8_t data) {
  if (!i2cStart()) return false;
  bool ok = true;
  ok &= i2cWriteByte(EEPROM_I2C_ADDR << 1);
  ok &= i2cWriteByte((uint8_t)(addr >> 8));
  ok &= i2cWriteByte((uint8_t)(addr & 0xFF));
  ok &= i2cWriteByte(data);
  i2cStop();
  eepromWaitReady();
  return ok;
}

void eepromWriteBlock(uint16_t addr, const uint8_t* data, uint8_t len) {
  uint8_t pos = 0;
  while (pos < len) {
    uint8_t pageRem = 64 - (uint8_t)((addr + pos) & 0x3F);
    uint8_t chunk = ((len - pos) < pageRem) ? (len - pos) : pageRem;
    i2cStart();
    i2cWriteByte(EEPROM_I2C_ADDR << 1);
    i2cWriteByte((uint8_t)((addr + pos) >> 8));
    i2cWriteByte((uint8_t)((addr + pos) & 0xFF));
    for (uint8_t i = 0; i < chunk; i++) i2cWriteByte(data[pos + i]);
    i2cStop();
    eepromWaitReady();
    pos += chunk;
  }
}

void eepromSecureWipe() {
  logInfo("EEPROM secure wipe start");
  eepromWriteByte(FIRST_RUN_ADDR, 0x00);
  eepromWriteByte(ATTEMPT_ADDR, 0x00);
  eepromWriteByte(BLOCK_TIME_ADDR, 0x00);
  uint8_t zeroBuf[RECORD_SIZE];
  memset(zeroBuf, 0x00, RECORD_SIZE);
  for (uint8_t i = 0; i < MAX_RECORDS; i++) {
    uint16_t a = RECORDS_START + (uint16_t)i * RECORD_SIZE;
    eepromWriteBlock(a, zeroBuf, RECORD_SIZE);
  }
  logInfo("EEPROM secure wipe done");
}

// ========== AES-256 ==========
class AES256 {
public:
  void set_key(const uint8_t* key) {
    KeyExpansion(key);
  }

  void encryptBlock(const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    AddRoundKey(0, s);
    for (uint8_t r = 1; r < 14; r++) {
      SubBytes(s);
      ShiftRows(s);
      MixColumns(s);
      AddRoundKey(r, s);
    }
    SubBytes(s);
    ShiftRows(s);
    AddRoundKey(14, s);
    memcpy(out, s, 16);
  }

  void decryptBlock(const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    AddRoundKey(14, s);
    for (int r = 13; r >= 1; r--) {
      InvShiftRows(s);
      InvSubBytes(s);
      AddRoundKey((uint8_t)r, s);
      InvMixColumns(s);
    }
    InvShiftRows(s);
    InvSubBytes(s);
    AddRoundKey(0, s);
    memcpy(out, s, 16);
  }

private:
  uint8_t RoundKey[240];
  static const uint8_t sbox[256];
  static const uint8_t rsbox[256];
  static const uint8_t Rcon[15];

  static uint8_t xtime(uint8_t x) {
    uint8_t y = (uint8_t)(x << 1);
    if (x & 0x80) y ^= 0x1B;
    return y;
  }
  static uint8_t mul2(uint8_t x) {
    return xtime(x);
  }
  static uint8_t mul3(uint8_t x) {
    return (uint8_t)(xtime(x) ^ x);
  }
  static uint8_t mul4(uint8_t x) {
    return xtime(xtime(x));
  }
  static uint8_t mul8(uint8_t x) {
    return xtime(xtime(xtime(x)));
  }
  static uint8_t mul9(uint8_t x) {
    return (uint8_t)(mul8(x) ^ x);
  }
  static uint8_t mul11(uint8_t x) {
    return (uint8_t)(mul8(x) ^ mul2(x) ^ x);
  }
  static uint8_t mul13(uint8_t x) {
    return (uint8_t)(mul8(x) ^ mul4(x) ^ x);
  }
  static uint8_t mul14(uint8_t x) {
    return (uint8_t)(mul8(x) ^ mul4(x) ^ mul2(x));
  }

  void KeyExpansion(const uint8_t* Key) {
    uint32_t i, j;
    uint8_t t[4];
    for (i = 0; i < 32; i++) RoundKey[i] = Key[i];
    for (i = 8; i < 60; i++) {
      for (j = 0; j < 4; j++) t[j] = RoundKey[(i - 1) * 4 + j];
      if ((i % 8) == 0) {
        uint8_t k = t[0];
        t[0] = t[1];
        t[1] = t[2];
        t[2] = t[3];
        t[3] = k;
        t[0] = sbox[t[0]];
        t[1] = sbox[t[1]];
        t[2] = sbox[t[2]];
        t[3] = sbox[t[3]];
        t[0] ^= Rcon[i / 8];
      } else if ((i % 8) == 4) {
        t[0] = sbox[t[0]];
        t[1] = sbox[t[1]];
        t[2] = sbox[t[2]];
        t[3] = sbox[t[3]];
      }
      for (j = 0; j < 4; j++) RoundKey[i * 4 + j] = RoundKey[(i - 8) * 4 + j] ^ t[j];
    }
  }

  void AddRoundKey(uint8_t r, uint8_t* s) {
    for (uint8_t i = 0; i < 16; i++) s[i] ^= RoundKey[r * 16 + i];
  }
  static void SubBytes(uint8_t* s) {
    for (uint8_t i = 0; i < 16; i++) s[i] = sbox[s[i]];
  }
  static void InvSubBytes(uint8_t* s) {
    for (uint8_t i = 0; i < 16; i++) s[i] = rsbox[s[i]];
  }

  static void ShiftRows(uint8_t* s) {
    uint8_t t;
    t = s[1];
    s[1] = s[5];
    s[5] = s[9];
    s[9] = s[13];
    s[13] = t;
    t = s[2];
    s[2] = s[10];
    s[10] = t;
    t = s[6];
    s[6] = s[14];
    s[14] = t;
    t = s[3];
    s[3] = s[15];
    s[15] = s[11];
    s[11] = s[7];
    s[7] = t;
  }
  static void InvShiftRows(uint8_t* s) {
    uint8_t t;
    t = s[13];
    s[13] = s[9];
    s[9] = s[5];
    s[5] = s[1];
    s[1] = t;
    t = s[2];
    s[2] = s[10];
    s[10] = t;
    t = s[6];
    s[6] = s[14];
    s[14] = t;
    t = s[3];
    s[3] = s[7];
    s[7] = s[11];
    s[11] = s[15];
    s[15] = t;
  }
  static void MixColumns(uint8_t* s) {
    for (uint8_t c = 0; c < 4; c++) {
      uint8_t i = c * 4, a0 = s[i], a1 = s[i + 1], a2 = s[i + 2], a3 = s[i + 3];
      s[i + 0] = (uint8_t)(mul2(a0) ^ mul3(a1) ^ a2 ^ a3);
      s[i + 1] = (uint8_t)(a0 ^ mul2(a1) ^ mul3(a2) ^ a3);
      s[i + 2] = (uint8_t)(a0 ^ a1 ^ mul2(a2) ^ mul3(a3));
      s[i + 3] = (uint8_t)(mul3(a0) ^ a1 ^ a2 ^ mul2(a3));
    }
  }
  static void InvMixColumns(uint8_t* s) {
    for (uint8_t c = 0; c < 4; c++) {
      uint8_t i = c * 4, a0 = s[i], a1 = s[i + 1], a2 = s[i + 2], a3 = s[i + 3];
      s[i + 0] = (uint8_t)(mul14(a0) ^ mul11(a1) ^ mul13(a2) ^ mul9(a3));
      s[i + 1] = (uint8_t)(mul9(a0) ^ mul14(a1) ^ mul11(a2) ^ mul13(a3));
      s[i + 2] = (uint8_t)(mul13(a0) ^ mul9(a1) ^ mul14(a2) ^ mul11(a3));
      s[i + 3] = (uint8_t)(mul11(a0) ^ mul13(a1) ^ mul9(a2) ^ mul14(a3));
    }
  }
};

const uint8_t AES256::Rcon[15] = {
  0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36, 0x6C, 0xD8, 0xAB, 0x4D
};
const uint8_t AES256::sbox[256] = {
  0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
  0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
  0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
  0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
  0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
  0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
  0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
  0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
  0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
  0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
  0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
  0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
  0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
  0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
  0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
  0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16
};
const uint8_t AES256::rsbox[256] = {
  0x52, 0x09, 0x6A, 0xD5, 0x30, 0x36, 0xA5, 0x38, 0xBF, 0x40, 0xA3, 0x9E, 0x81, 0xF3, 0xD7, 0xFB,
  0x7C, 0xE3, 0x39, 0x82, 0x9B, 0x2F, 0xFF, 0x87, 0x34, 0x8E, 0x43, 0x44, 0xC4, 0xDE, 0xE9, 0xCB,
  0x54, 0x7B, 0x94, 0x32, 0xA6, 0xC2, 0x23, 0x3D, 0xEE, 0x4C, 0x95, 0x0B, 0x42, 0xFA, 0xC3, 0x4E,
  0x08, 0x2E, 0xA1, 0x66, 0x28, 0xD9, 0x24, 0xB2, 0x76, 0x5B, 0xA2, 0x49, 0x6D, 0x8B, 0xD1, 0x25,
  0x72, 0xF8, 0xF6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xD4, 0xA4, 0x5C, 0xCC, 0x5D, 0x65, 0xB6, 0x92,
  0x6C, 0x70, 0x48, 0x50, 0xFD, 0xED, 0xB9, 0xDA, 0x5E, 0x15, 0x46, 0x57, 0xA7, 0x8D, 0x9D, 0x84,
  0x90, 0xD8, 0xAB, 0x00, 0x8C, 0xBC, 0xD3, 0x0A, 0xF7, 0xE4, 0x58, 0x05, 0xB8, 0xB3, 0x45, 0x06,
  0xD0, 0x2C, 0x1E, 0x8F, 0xCA, 0x3F, 0x0F, 0x02, 0xC1, 0xAF, 0xBD, 0x03, 0x01, 0x13, 0x8A, 0x6B,
  0x3A, 0x91, 0x11, 0x41, 0x4F, 0x67, 0xDC, 0xEA, 0x97, 0xF2, 0xCF, 0xCE, 0xF0, 0xB4, 0xE6, 0x73,
  0x96, 0xAC, 0x74, 0x22, 0xE7, 0xAD, 0x35, 0x85, 0xE2, 0xF9, 0x37, 0xE8, 0x1C, 0x75, 0xDF, 0x6E,
  0x47, 0xF1, 0x1A, 0x71, 0x1D, 0x29, 0xC5, 0x89, 0x6F, 0xB7, 0x62, 0x0E, 0xAA, 0x18, 0xBE, 0x1B,
  0xFC, 0x56, 0x3E, 0x4B, 0xC6, 0xD2, 0x79, 0x20, 0x9A, 0xDB, 0xC0, 0xFE, 0x78, 0xCD, 0x5A, 0xF4,
  0x1F, 0xDD, 0xA8, 0x33, 0x88, 0x07, 0xC7, 0x31, 0xB1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xEC, 0x5F,
  0x60, 0x51, 0x7F, 0xA9, 0x19, 0xB5, 0x4A, 0x0D, 0x2D, 0xE5, 0x7A, 0x9F, 0x93, 0xC9, 0x9C, 0xEF,
  0xA0, 0xE0, 0x3B, 0x4D, 0xAE, 0x2A, 0xF5, 0xB0, 0xC8, 0xEB, 0xBB, 0x3C, 0x83, 0x53, 0x99, 0x61,
  0x17, 0x2B, 0x04, 0x7E, 0xBA, 0x77, 0xD6, 0x26, 0xE1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0C, 0x7D
};

// ========== CRYPTO ==========
uint8_t masterKey[32];
AES256 aes256;

void generateIV(uint8_t* iv) {
  for (int i = 0; i < 16; i++) {
    uint32_t s = SysTick->VAL ^ (uint32_t)micros();
    s ^= (uint32_t)analogRead(ENTROPY_PIN) << ((i * 3) & 15);
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    iv[i] = (uint8_t)(s & 0xFF);
    delayMicroseconds(3);
  }
}

void encryptDataCBC(uint8_t* pt, uint8_t* ct, uint8_t* iv) {
  aes256.set_key(masterKey);
  uint8_t b[16];
  for (int i = 0; i < 16; i++) b[i] = pt[i] ^ iv[i];
  aes256.encryptBlock(b, ct);
  for (int i = 0; i < 16; i++) b[i] = pt[16 + i] ^ ct[i];
  aes256.encryptBlock(b, ct + 16);
  for (int i = 0; i < 16; i++) b[i] = pt[32 + i] ^ ct[16 + i];
  aes256.encryptBlock(b, ct + 32);
}

void decryptDataCBC(uint8_t* ct, uint8_t* pt, uint8_t* iv) {
  aes256.set_key(masterKey);
  uint8_t b[16];
  aes256.decryptBlock(ct, b);
  for (int i = 0; i < 16; i++) pt[i] = b[i] ^ iv[i];
  aes256.decryptBlock(ct + 16, b);
  for (int i = 0; i < 16; i++) pt[16 + i] = b[i] ^ ct[i];
  aes256.decryptBlock(ct + 32, b);
  for (int i = 0; i < 16; i++) pt[32 + i] = b[i] ^ ct[16 + i];
}

void generateMasterKey() {
  logInfo("Generating master key");
  uint32_t s = SysTick->VAL ^ (uint32_t)micros();
  s ^= ((uint32_t)analogRead(ENTROPY_PIN) << 16);
  for (int i = 0; i < 32; i++) {
    s ^= SysTick->VAL;
    for (int j = 0; j < 4; j++) {
      s ^= (uint32_t)analogRead(ENTROPY_PIN) << ((i + j) & 15);
    }
    s ^= (uint32_t)micros();
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    masterKey[i] = (uint8_t)(s & 0xFF);
    delayMicroseconds(7);
  }
  logInfo("Master key generated");
}

bool saveKeyToFlash() {
  logInfo("Saving master key to flash");
  if (!flashErasePage(FLASH_KEY_ADDR)) {
    logError("Flash erase failed");
    return false;
  }
  uint32_t magic = FLASH_KEY_MAGIC;
  if (!flashWriteBlock(FLASH_KEY_ADDR, (uint8_t*)&magic, 4)) {
    logError("Write magic failed");
    return false;
  }
  if (!flashWriteBlock(FLASH_KEY_ADDR + 4, masterKey, 32)) {
    logError("Write key failed");
    return false;
  }
  uint8_t v[32];
  flashReadBlock(FLASH_KEY_ADDR + 4, v, 32);
  if (memcmp(masterKey, v, 32) != 0) {
    logError("Flash verify failed");
    return false;
  }
  logInfo("Master key saved");
  return true;
}

bool loadKeyFromFlash() {
  if (!flashKeyExists()) {
    logInfo("No master key in flash");
    return false;
  }
  flashReadBlock(FLASH_KEY_ADDR + 4, masterKey, 32);
  bool allFF = true;
  for (int i = 0; i < 32; i++)
    if (masterKey[i] != 0xFF) {
      allFF = false;
      break;
    }
  if (allFF) {
    logError("Master key all 0xFF");
    return false;
  }
  logInfo("Master key loaded");
  return true;
}

void eraseKeyFromFlash() {
  logInfo("Erasing master key from flash");
  if (flashErasePage(FLASH_KEY_ADDR)) logInfo("Erased");
  else logError("Erase failed");
  memset(masterKey, 0, 32);
}

// ========== R503 ==========
void r503SendPacket(uint8_t pktType, const uint8_t* data, uint8_t dlen) {
  uart2_write(0xEF);
  uart2_write(0x01);
  uart2_write(0xFF);
  uart2_write(0xFF);
  uart2_write(0xFF);
  uart2_write(0xFF);
  uart2_write(pktType);
  uint16_t length = (uint16_t)dlen + 2;
  uart2_write((uint8_t)(length >> 8));
  uart2_write((uint8_t)(length & 0xFF));
  uint16_t cs = (uint16_t)pktType + (uint8_t)(length >> 8) + (uint8_t)(length & 0xFF);
  for (uint8_t i = 0; i < dlen; i++) {
    uart2_write(data[i]);
    cs += data[i];
  }
  uart2_write((uint8_t)(cs >> 8));
  uart2_write((uint8_t)(cs & 0xFF));
}

static int8_t hexCharVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static uint8_t parseScanLine(const char* str) {
  r503BufIdx = 0;
  const char* p = str;
  while (*p && r503BufIdx < R503_BUF_SIZE) {
    while (*p && hexCharVal(*p) < 0) p++;
    if (!*p) break;
    int8_t h = hexCharVal(*p++);
    if (h < 0) break;
    int8_t l = hexCharVal(*p);
    if (l >= 0) {
      r503Buf[r503BufIdx++] = (uint8_t)((h << 4) | l);
      p++;
    }
  }
  return r503BufIdx;
}

static char scanLineBuf[256];
static uint8_t scanLineIdx = 0;
static bool scanLineRdy = false;

void readScannerTerminal() {
  while (true) {
    int raw = uart2_read();
    if (raw < 0) break;
    char c = (char)(raw & 0xFF);
    if (c == '\n' || c == '\r') {
      if (scanLineIdx > 0) {
        scanLineBuf[scanLineIdx] = '\0';
        scanLineRdy = true;
        scanLineIdx = 0;
      }
    } else if (c == 8 || c == 127) {
      if (scanLineIdx > 0) scanLineIdx--;
    } else if (c >= 32 && c < 127) {
      if (scanLineIdx < sizeof(scanLineBuf) - 1) scanLineBuf[scanLineIdx++] = c;
    }
  }
}

bool r503ReceiveACK(uint8_t* cc, uint32_t timeoutMs) {
  logInfo("Waiting R503 ACK...");
  unsigned long deadline = millis() + timeoutMs;
  while (millis() < deadline) {
    readScannerTerminal();
    if (!scanLineRdy) {
      delay(10);
      continue;
    }
    scanLineRdy = false;
    uint8_t len = parseScanLine(scanLineBuf);
    if (len == 0) {
      logError("R503: empty input");
      continue;
    }
    SerialPC.print("[R503 RAW] ");
    transport_writeln(scanLineBuf);
    if (len < 12) {
      logError("R503: packet too short");
      continue;
    }
    if (r503Buf[0] != 0xEF || r503Buf[1] != 0x01) {
      logError("R503: invalid header");
      continue;
    }
    if (r503Buf[6] != R503_PKT_ACK) {
      logError("R503: not ACK");
      continue;
    }
    uint16_t plen = ((uint16_t)r503Buf[7] << 8) | r503Buf[8];
    if (len < 9 + plen) {
      logError("R503: incomplete");
      continue;
    }
    uint16_t calcCS = R503_PKT_ACK + (uint8_t)(plen >> 8) + (uint8_t)(plen & 0xFF);
    for (uint16_t i = 9; i < 9 + plen - 2; i++) calcCS += r503Buf[i];
    uint16_t rxCS = ((uint16_t)r503Buf[9 + plen - 2] << 8) | r503Buf[9 + plen - 1];
    if (calcCS != rxCS) {
      logError("R503: checksum mismatch");
      continue;
    }
    if (cc) *cc = r503Buf[9];
    SerialPC.print("[R503] CC: 0x");
    if (*cc < 0x10) SerialPC.print("0");
    char ccBuf[8];
    snprintf(ccBuf, sizeof(ccBuf), "%02X", *cc);
    transport_writeln(ccBuf);
    logInfo("R503 ACK OK");
    return true;
  }
  logError("R503: timeout");
  return false;
}

bool r503HandShake() {
  logInfo("R503 HandShake");
  uint8_t cmd = 0x40;
  r503SendPacket(R503_PKT_CMD, &cmd, 1);
  uint8_t cc = 0xFF;
  if (!r503ReceiveACK(&cc, R503_TIMEOUT_HANDSHAKE)) return false;
  if (cc != R503_OK) {
    logError("HandShake failed");
    return false;
  }
  logInfo("R503 HandShake OK");
  return true;
}

bool r503AutoEnroll(uint16_t modelID, uint8_t tryCount, uint8_t config) {
  logInfo("R503 AutoEnroll");
  uint8_t p[5] = { R503_CMD_AUTOENROLL, (uint8_t)(modelID >> 8), (uint8_t)(modelID & 0xFF), tryCount, config };
  r503SendPacket(R503_PKT_CMD, p, 5);
  uint8_t cc = 0xFF;
  if (!r503ReceiveACK(&cc, R503_TIMEOUT_AUTOENROLL)) return false;
  if (cc == R503_OK) {
    logInfo("AutoEnroll OK");
    return true;
  }
  logError("AutoEnroll failed");
  return false;
}

// ============================================================
// ИСПРАВЛЕНИЕ 1: r503AutoIdentify с автоповтором при ошибке
// Если датчик вернул ошибку (не R503_OK) — повторяем запрос
// немедленно. Выходим только при успехе или таймауте.
// ============================================================
// ============================================================
// r503AutoIdentify — ОДИН запрос, ОДИН ответ.
// Возвращает:
//   true  — палец совпал (cc=0x00)
//   false — любая ошибка или таймаут
// cc передаётся наружу через outCC для анализа причины.
// ============================================================
bool r503AutoIdentify(uint8_t secLevel, uint8_t timeoutSec,
                      uint16_t* matchedID, uint16_t* score,
                      uint8_t* outCC = nullptr) {
  uint8_t p[8] = { R503_CMD_AUTOIDENTIFY, secLevel, 0, 0, 0, 0, timeoutSec, 0 };
  r503SendPacket(R503_PKT_CMD, p, 8);

  uint8_t cc = 0xFF;
  // Таймаут = время датчика + небольшой запас
  uint32_t timeout = (uint32_t)timeoutSec * 1000UL + 3000UL;
  bool gotACK = r503ReceiveACK(&cc, timeout);

  if (outCC) *outCC = cc;

  if (!gotACK) {
    logError("AutoIdentify: no response");
    return false;
  }

  if (cc == R503_OK) {
    if (matchedID) *matchedID = ((uint16_t)r503Buf[10] << 8) | r503Buf[11];
    if (score) *score = ((uint16_t)r503Buf[12] << 8) | r503Buf[13];
    logInfo("AutoIdentify OK");
    return true;
  }

  SerialPC.print("[WARN] AutoIdentify cc=0x");
  if (cc < 0x10) SerialPC.print("0");
  char ccBuf[8];
  snprintf(ccBuf, sizeof(ccBuf), "%02X", cc);
  transport_writeln(ccBuf);
  return false;
}

bool r503Empty() {
  logInfo("R503 Empty");
  uint8_t cmd = R503_CMD_EMPTY;
  r503SendPacket(R503_PKT_CMD, &cmd, 1);
  uint8_t cc = 0xFF;
  if (!r503ReceiveACK(&cc, R503_TIMEOUT_EMPTY)) return false;
  if (cc != R503_OK) {
    logError("Empty failed");
    return false;
  }
  logInfo("R503 Empty OK");
  return true;
}

// ========== КНОПКА ==========
static bool g_btnStable = HIGH;
static bool g_btnLastRaw = HIGH;
static unsigned long g_btnDebounce = 0;
static unsigned long g_btnPressTime = 0;
static bool g_btnLongFired = false;
static bool g_factoryResetRequested = false;

void btnInit() {
  RCC->APB2ENR |= RCC_APB2ENR_IOPAEN;
  GPIOA->CRL &= ~(0xFUL << 0);
  GPIOA->CRL |= (0x8UL << 0);
  GPIOA->ODR |= (1UL << 0);
  delay(5);
  g_btnStable = (GPIOA->IDR & (1 << 0)) ? HIGH : LOW;
  g_btnLastRaw = g_btnStable;
  logInfo("Button initialized");
}

void btnUpdate() {
  bool raw = (GPIOA->IDR & (1 << 0)) ? HIGH : LOW;
  unsigned long now = millis();
  if (raw != g_btnLastRaw) {
    g_btnLastRaw = raw;
    g_btnDebounce = now;
  }
  if ((now - g_btnDebounce) > BTN_DEBOUNCE_MS && raw != g_btnStable) {
    g_btnStable = raw;
    if (g_btnStable == LOW) {
      g_btnPressTime = now;
      g_btnLongFired = false;
    }
  }
  if (g_btnStable == LOW && !g_btnLongFired && (now - g_btnPressTime) >= BTN_LONG_PRESS_MS) {
    g_btnLongFired = true;
    g_factoryResetRequested = true;
    logInfo("Long press — factory reset requested");
  }
}

// ========== ЗАПИСИ ==========
int addRecord(const char* s, const char* l, const char* p) {

  for (int i = 0; i < MAX_RECORDS; i++) {

    uint16_t addr = RECORDS_START + (uint16_t)i * RECORD_SIZE;

    if (eepromReadByte(addr) != RECORD_MARKER_VALID) {

      uint8_t plain[DATA_SIZE];
      memset(plain, 0, DATA_SIZE);

      strncpy((char*)plain, s, SERVICE_SIZE);
      strncpy((char*)plain + SERVICE_SIZE, l, LOGIN_SIZE);
      strncpy((char*)plain + SERVICE_SIZE + LOGIN_SIZE, p, PASS_SIZE);

      uint8_t iv[16];
      generateIV(iv);

      uint8_t cipher[DATA_SIZE];
      encryptDataCBC(plain, cipher, iv);

      uint8_t tempBuf[16 + DATA_SIZE];
      memcpy(tempBuf, iv, 16);
      memcpy(tempBuf + 16, cipher, DATA_SIZE);

      uint16_t crc = crc16_ccitt(tempBuf, sizeof(tempBuf));

      // 1. marker = EMPTY (страховка)
      eepromWriteByte(addr, RECORD_MARKER_EMPTY);

      // 2. запись IV + cipher
      eepromWriteBlock(addr + 1, tempBuf, sizeof(tempBuf));

      // 3. запись CRC
      eepromWriteByte(addr + 1 + sizeof(tempBuf), (uint8_t)(crc >> 8));
      eepromWriteByte(addr + 2 + sizeof(tempBuf), (uint8_t)(crc & 0xFF));

      // 4. проверка
      uint8_t verify[sizeof(tempBuf)];
      eepromReadBlock(addr + 1, verify, sizeof(tempBuf));

      if (memcmp(verify, tempBuf, sizeof(tempBuf)) != 0) {
        logError("EEPROM verify failed");
        return -1;
      }

      // 5. marker = VALID (последним!)
      eepromWriteByte(addr, RECORD_MARKER_VALID);

      memset(plain, 0, DATA_SIZE);

      logInfo("Record added with CRC");
      return i;
    }
  }

  logError("Storage full");
  return -1;
}

bool getRecord(int i, char* s, char* l, char* p) {

  if (i < 0 || i >= MAX_RECORDS)
    return false;

  uint16_t addr = RECORDS_START + (uint16_t)i * RECORD_SIZE;

  if (eepromReadByte(addr) != RECORD_MARKER_VALID)
    return false;

  uint8_t iv[16];
  uint8_t cipher[DATA_SIZE];

  eepromReadBlock(addr + 1, iv, 16);
  eepromReadBlock(addr + 1 + 16, cipher, DATA_SIZE);

  uint8_t stored_crc_h = eepromReadByte(addr + 1 + 16 + DATA_SIZE);
  uint8_t stored_crc_l = eepromReadByte(addr + 2 + 16 + DATA_SIZE);

  uint16_t stored_crc = ((uint16_t)stored_crc_h << 8) | stored_crc_l;

  uint8_t tempBuf[16 + DATA_SIZE];
  memcpy(tempBuf, iv, 16);
  memcpy(tempBuf + 16, cipher, DATA_SIZE);

  uint16_t calc_crc = crc16_ccitt(tempBuf, sizeof(tempBuf));

  if (calc_crc != stored_crc) {
    logError("CRC mismatch — corrupted record");
    return false;
  }

  uint8_t plain[DATA_SIZE];
  decryptDataCBC(cipher, plain, iv);

  if (s) {
    strncpy(s, (char*)plain, SERVICE_SIZE);
    s[SERVICE_SIZE] = 0;
  }

  if (l) {
    strncpy(l, (char*)plain + SERVICE_SIZE, LOGIN_SIZE);
    l[LOGIN_SIZE] = 0;
  }

  if (p) {
    strncpy(p, (char*)plain + SERVICE_SIZE + LOGIN_SIZE, PASS_SIZE);
    p[PASS_SIZE] = 0;
  }

  memset(plain, 0, DATA_SIZE);
  return true;
}

bool deleteRecord(int i) {
  if (i < 0 || i >= MAX_RECORDS) return false;
  uint16_t a = RECORDS_START + (uint16_t)i * RECORD_SIZE;
  if (eepromReadByte(a) != RECORD_MARKER_VALID) return false;
  eepromWriteByte(a, RECORD_MARKER_EMPTY);
  logInfo("Record deleted");
  return true;
}

// ========== КОМАНДЫ ==========
static char cmdBuf[64];
static int cmdIdx = 0;
static bool cmdRdy = false;
static bool hasChars = false;
static unsigned long lastCharTime = 0;

uint8_t attempt = 0;
uint8_t block_time = 0;
unsigned long blockStart = 0;
unsigned long sessStart = 0;
const unsigned long TBLOCK = 30000UL;
const unsigned long STIMEOUT = 60000UL;

int selRec = -1;
static char g_pendingCmd[64];
static bool g_hasPending = false;
static char g_activeCmd[64];
static bool g_cmdNeedHID = false;

void runCmd(const char* rawCmd);

const char* getStateName(State s) {
  switch (s) {
    case ST_INIT: return "INIT";
    case ST_SELF_TEST: return "SELF_TEST";
    case ST_CHECK_FIRST_RUN: return "CHECK_FIRST_RUN";
    case ST_ENROLL_MODE: return "ENROLL_MODE";
    case ST_LOCKED: return "LOCKED";
    case ST_WAIT_AUTH: return "WAIT_AUTH";
    case ST_TEMP_BLOCK: return "TEMP_BLOCK";
    case ST_HARD_BLOCK: return "HARD_BLOCK";
    case ST_SESSION_ACTIVE: return "SESSION_ACTIVE";
    case ST_PROCESS_CMD: return "PROCESS_CMD";
    case ST_HID_OUTPUT: return "HID_OUTPUT";
    case ST_SESSION_TIMEOUT: return "SESSION_TIMEOUT";
    case ST_FACTORY_RESET: return "FACTORY_RESET";
    case ST_ERROR_STATE: return "ERROR_STATE";
    default: return "UNKNOWN";
  }
}

void doFactoryReset() {
  logInfo("===== FACTORY RESET =====");
  if (!r503Empty()) {
    logError("R503 reset failed");
    currentState = ST_ERROR_STATE;
    return;
  }
  eraseKeyFromFlash();
  eepromSecureWipe();
  hardBlockNotified = false;
  attempt = 0;
  block_time = 0;
  selRec = -1;
  g_hasPending = false;
  memset(g_pendingCmd, 0, sizeof(g_pendingCmd));
  memset(g_activeCmd, 0, sizeof(g_activeCmd));
  memset(masterKey, 0, 32);
  logInfo("===== FACTORY RESET DONE =====");
  currentState = ST_INIT;
}

void processCmd() {
  while (cmdIdx > 0 && cmdBuf[cmdIdx - 1] == ' ') cmdIdx--;
  cmdBuf[cmdIdx] = '\0';
  if (!cmdIdx) {
    cmdIdx = 0;
    memset(cmdBuf, 0, sizeof(cmdBuf));
    return;
  }
  if (currentState == ST_WAIT_AUTH) {
    logInfo("Auth in progress, command ignored");
    cmdIdx = 0;
    memset(cmdBuf, 0, sizeof(cmdBuf));
    return;
  }

  switch (currentState) {
    case ST_SESSION_ACTIVE:
      strncpy(g_activeCmd, cmdBuf, 63);
      g_activeCmd[63] = 0;
      currentState = ST_PROCESS_CMD;
      break;

    case ST_LOCKED:
      {
        strncpy(g_pendingCmd, cmdBuf, 63);
        g_pendingCmd[63] = 0;
        g_hasPending = true;
        logInfo("Command queued, starting auth");
        uint8_t p[8] = { R503_CMD_AUTOIDENTIFY, 0x03, 0, 0, 0, 0, 10, 0 };
        r503SendPacket(R503_PKT_CMD, p, 8);
        currentState = ST_WAIT_AUTH;
        break;
      }

    case ST_HARD_BLOCK:
    case ST_ERROR_STATE:
      {
        char up[64];
        strncpy(up, cmdBuf, 63);
        up[63] = 0;
        for (uint8_t i = 0; up[i]; i++)
          if (up[i] >= 'a' && up[i] <= 'z') up[i] -= 32;
        if (strcmp(up, "FACTORY_RESET") == 0 || strcmp(up, "HELP") == 0 || strcmp(up, "STATUS") == 0)
          runCmd(cmdBuf);
        else logInfo("Blocked. Use FACTORY_RESET");
        break;
      }

    case ST_TEMP_BLOCK:
      {
        unsigned long rem = TBLOCK - (millis() - blockStart);
        SerialPC.print("[WARN] Blocked. Wait ");
        SerialPC.print(rem / 1000);
        transport_writeln("s");
        break;
      }

    default: logInfo("Not ready"); break;
  }
  cmdIdx = 0;
  memset(cmdBuf, 0, sizeof(cmdBuf));
}

void runCmd(const char* rawCmd) {

  char up[64];
  strncpy(up, rawCmd, 63);
  up[63] = 0;

  for (uint8_t i = 0; up[i]; i++)
    if (up[i] >= 'a' && up[i] <= 'z')
      up[i] -= 32;

  g_cmdNeedHID = false;
  bool opSuccess = true;

  char outBuf[64];

  // ===== GET_INFO =====
  if (strcmp(up, "GET_INFO") == 0) {

    transport_writeln("PROTO=1.0");
    transport_writeln("FW=2.0");

    snprintf(outBuf, sizeof(outBuf), "MAX_REC=%d", MAX_RECORDS);
    transport_writeln(outBuf);
  }

  // ===== HELP =====
  else if (strcmp(up, "HELP") == 0) {

    transport_writeln("=== COMMANDS ===");
    transport_writeln("HELP / STATUS / GET_INFO");
    transport_writeln("LIST_RECORDS / SELECT_RECORD <n> / TYPE_SELECTED");
    transport_writeln("ADD <svc> <login> <pass>");
    transport_writeln("UPDATE_RECORD <id> <svc> <login> <pass>");
    transport_writeln("DELETE <n> / FACTORY_RESET");
    transport_writeln("================");
  }

  // ===== STATUS =====
  else if (strcmp(up, "STATUS") == 0) {

    transport_writeln("=== STATUS ===");

    snprintf(outBuf, sizeof(outBuf), "Attempts: %d", attempt);
    transport_writeln(outBuf);

    snprintf(outBuf, sizeof(outBuf), "Blocks: %d", block_time);
    transport_writeln(outBuf);

    if (selRec >= 0) {
      snprintf(outBuf, sizeof(outBuf), "Selected: %d", selRec);
    } else {
      snprintf(outBuf, sizeof(outBuf), "Selected: none");
    }
    transport_writeln(outBuf);

    transport_writeln("==============");
  }

  // ===== FACTORY_RESET =====
  else if (strcmp(up, "FACTORY_RESET") == 0) {
    doFactoryReset();
    transport_writeln("OP_OK");
    return;
  }

  // ===== LIST_RECORDS =====
  else if (strcmp(up, "LIST_RECORDS") == 0) {

    transport_writeln("--- Records ---");

    bool found = false;

    for (int i = 0; i < MAX_RECORDS; i++) {
      char svc[SERVICE_SIZE + 1] = { 0 };

      if (getRecord(i, svc, NULL, NULL)) {
        snprintf(outBuf, sizeof(outBuf), "[%d] %s", i, svc);
        transport_writeln(outBuf);
        found = true;
      }
    }

    if (!found)
      transport_writeln("(empty)");

    sessStart = millis();
  }

  // ===== SELECT_RECORD =====
  else if (strncmp(up, "SELECT_RECORD ", 14) == 0) {

    int x = atoi(up + 14);
    char svc[SERVICE_SIZE + 1] = { 0 };

    if (x >= 0 && x < MAX_RECORDS && getRecord(x, svc, NULL, NULL)) {
      selRec = x;
      transport_writeln("SELECT_OK");
    } else {
      transport_writeln("SELECT_ERROR");
      opSuccess = false;
    }

    sessStart = millis();
  }

  // ===== TYPE_SELECTED =====
  else if (strcmp(up, "TYPE_SELECTED") == 0) {

    if (selRec < 0) {
      transport_writeln("TYPE_ERROR");
      opSuccess = false;
    } else {
      g_cmdNeedHID = true;
      transport_writeln("TYPE_OK");
      transport_writeln("OP_OK");
      return;
    }
  }

  // ===== ADD =====
  else if (strncmp(up, "ADD ", 4) == 0) {

    char t[60];
    strncpy(t, rawCmd + 4, 59);
    t[59] = 0;

    char* a = strtok(t, " ");
    char* b = strtok(NULL, " ");
    char* c = strtok(NULL, " ");

    if (a && b && c) {
      int slot = addRecord(a, b, c);
      if (slot >= 0) {
        transport_writeln("ADD_OK");
      } else {
        transport_writeln("ADD_ERROR");
        opSuccess = false;
      }
    } else {
      transport_writeln("ADD_ERROR");
      opSuccess = false;
    }

    sessStart = millis();
  }

  // ===== UPDATE_RECORD =====
  else if (strncmp(up, "UPDATE_RECORD ", 14) == 0) {

    char t[60];
    strncpy(t, rawCmd + 14, 59);
    t[59] = 0;

    char* id = strtok(t, " ");
    char* a = strtok(NULL, " ");
    char* b = strtok(NULL, " ");
    char* c = strtok(NULL, " ");

    if (id && a && b && c) {

      int idx = atoi(id);

      if (idx >= 0 && idx < MAX_RECORDS) {

        deleteRecord(idx);
        int res = addRecord(a, b, c);

        if (res >= 0) {
          transport_writeln("UPDATE_OK");
        } else {
          transport_writeln("UPDATE_ERROR");
          opSuccess = false;
        }

      } else {
        transport_writeln("UPDATE_ERROR");
        opSuccess = false;
      }

    } else {
      transport_writeln("UPDATE_ERROR");
      opSuccess = false;
    }

    sessStart = millis();
  }

  // ===== DELETE =====
  else if (strncmp(up, "DELETE ", 7) == 0) {

    int idx = atoi(up + 7);

    if (deleteRecord(idx)) {
      transport_writeln("DELETE_OK");
      if (selRec == idx)
        selRec = -1;
    } else {
      transport_writeln("DELETE_ERROR");
      opSuccess = false;
    }

    sessStart = millis();
  }

  // ===== UNKNOWN COMMAND =====
  else {
    transport_writeln("UNKNOWN_CMD");
    opSuccess = false;
  }

  // ===== FORMAL END OF OPERATION =====
  if (opSuccess)
    transport_writeln("OP_OK");
  else
    transport_writeln("OP_ERROR");
}

// ========== SETUP ==========
void setup() {
  delay(200);
  // При 72 МГц USART бодрейт пересчитывается автоматически через HAL
  SerialPC.begin(9600);
  SerialSensor.begin(9600);

  USART1->CR1 &= ~USART_CR1_RXNEIE;
  USART2->CR1 &= ~USART_CR1_RXNEIE;
  USART1->CR3 &= ~USART_CR3_EIE;
  USART2->CR3 &= ~USART_CR3_EIE;
  {
    volatile uint32_t t = USART1->SR;
    t = USART1->DR;
    (void)t;
  }
  {
    volatile uint32_t t = USART2->SR;
    t = USART2->DR;
    (void)t;
  }

  RCC->APB2ENR |= RCC_APB2ENR_IOPAEN;
  GPIOA->CRH = (GPIOA->CRH & ~(0xFUL << 0)) | (0x4UL << 0);
  pinMode(ENTROPY_PIN, INPUT_ANALOG);

  i2cInit();
  memset(masterKey, 0, 32);
  g_hasPending = false;
  memset(g_pendingCmd, 0, sizeof(g_pendingCmd));
  memset(g_activeCmd, 0, sizeof(g_activeCmd));

  logInfo("========================================");
  logInfo(" Biometric Password Manager v2.0");
  logInfo(" CPU: 72 MHz (HSE 8MHz x PLL9)");
  logInfo(" USB: 48 MHz");
  logInfo("========================================");
  btnInit();
}
void clearMasterKeyFromRAM() {
  memset(masterKey, 0, sizeof(masterKey));
  logInfo("Master key cleared from RAM");
}
// ========== LOOP ==========
void loop() {
  btnUpdate();

  if (g_factoryResetRequested) {
    g_factoryResetRequested = false;
    doFactoryReset();
    return;
  }

  if (currentState != ST_INIT) {
    int raw = transport_read();
    if (raw >= 0) {
      uint8_t b = (uint8_t)raw;
      if (b == 0xAA) {
        logInfo("App reconnect");
        delay(50);
        SerialPC.write((uint8_t)0xBB);
        SerialPC.flush();
        delay(20);
        SerialPC.print("[STATE] -> ");
        transport_writeln(getStateName(currentState));
        SerialPC.flush();
      } else if (b >= 32 && b < 127) {
        if (currentState != ST_ENROLL_MODE && currentState != ST_WAIT_AUTH) {
          char c = (char)b;
          if (c == '\n' || c == '\r') {
            if (cmdIdx > 0) {
              cmdBuf[cmdIdx] = '\0';
              cmdRdy = true;
            }
            hasChars = false;
          } else if (c == 8 || c == 127) {
            if (cmdIdx > 0) {
              cmdIdx--;
              SerialPC.print("\b \b");
            }
          } else {
            if (cmdIdx < (int)(sizeof(cmdBuf) - 2)) {
              cmdBuf[cmdIdx++] = c;
              SerialPC.print(c);
              hasChars = true;
              lastCharTime = millis();
            }
          }
        }
      }
    }
  }

  if (currentState != ST_ENROLL_MODE && currentState != ST_WAIT_AUTH && currentState != ST_INIT) {
    if (hasChars && !cmdRdy && cmdIdx > 0 && (millis() - lastCharTime) > 500) {
      cmdBuf[cmdIdx] = '\0';
      cmdRdy = true;
      hasChars = false;
    }
    if (cmdRdy) {
      cmdRdy = false;
      processCmd();
    }
  }

  // USB power detect
  {
    static bool lastUsb = false, usbReady = false;
    if (!usbReady) {
      if (millis() > 2000) {
        usbReady = true;
        lastUsb = (bool)digitalRead(USB_POWER_PIN);
      }
    } else {
      bool nowUsb = (bool)digitalRead(USB_POWER_PIN);
      if (nowUsb && !lastUsb) {
        logInfo("USB connected");
        currentState = ST_INIT;
      }
      if (!nowUsb && lastUsb) logInfo("USB disconnected");
      lastUsb = nowUsb;
    }
  }

  // State logging
  if (currentState != lastLoggedState) {
    SerialPC.print("[STATE] -> ");
    transport_writeln(getStateName(currentState));
    lastLoggedState = currentState;
  }

  // ===== STATE MACHINE =====
  switch (currentState) {

    case ST_INIT:
      {
        logInfo("Waiting for app connection...");
        unsigned long start = millis();
        while (true) {
          btnUpdate();
          if (g_factoryResetRequested) {
            g_factoryResetRequested = false;
            doFactoryReset();
            return;
          }
          int raw = transport_read();
          if (raw >= 0 && (uint8_t)raw == 0xAA) {
            SerialPC.write(0xBB);
            logInfo("App connected");
            currentState = ST_SELF_TEST;
            break;
          }
          if (millis() - start > 60000UL) {
            logError("Connection timeout");
            currentState = ST_ERROR_STATE;
            errorStart = millis();
            errorTimerActive = true;
            break;
          }
        }
        break;
      }

    case ST_SELF_TEST:
      {
        bool ok = true;
        logInfo("===== SELF TEST =====");

        // ── Тест RAM ──────────────────────────────────────────────────
        {
          volatile uint8_t v = 0x55;
          if (v == 0x55) v = 0xAA;
          if (v != 0xAA) {
            logError("RAM FAIL");
            ok = false;
          } else {
            logInfo("RAM OK");
          }
        }

        // ── Тест EEPROM ───────────────────────────────────────────────
        if (ok) {
          if (!eepromPresent()) {
            logError("EEPROM FAIL");
            ok = false;
          } else {
            logInfo("EEPROM OK");
          }
        }

        // ── Тест R503 ─────────────────────────────────────────────────
        if (ok) {
          if (!r503HandShake()) {
            logError("R503 FAIL");
            ok = false;
          } else {
            logInfo("R503 OK");
          }
        }

        // ── Тест AES ──────────────────────────────────────────────────
        if (ok) {
          const uint8_t k[32] = {
            0x60, 0x3D, 0xEB, 0x10, 0x15, 0xCA, 0x71, 0xBE,
            0x2B, 0x73, 0xAE, 0xF0, 0x85, 0x7D, 0x77, 0x81,
            0x1F, 0x35, 0x2C, 0x07, 0x3B, 0x61, 0x08, 0xD7,
            0x2D, 0x98, 0x10, 0xA3, 0x09, 0x14, 0xDF, 0xF4
          };
          const uint8_t pt[16] = {
            0x6B, 0xC1, 0xBE, 0xE2, 0x2E, 0x40, 0x9F, 0x96,
            0xE9, 0x3D, 0x7E, 0x11, 0x73, 0x93, 0x17, 0x2A
          };
          const uint8_t ex[16] = {
            0xF3, 0xEE, 0xD1, 0xBD, 0xB5, 0xD2, 0xA0, 0x3C,
            0x06, 0x4B, 0x5A, 0x7E, 0x3D, 0xB1, 0x81, 0xF8
          };
          uint8_t ct[16], dt[16];
          AES256 t;
          t.set_key(k);
          t.encryptBlock(pt, ct);
          t.decryptBlock(ct, dt);
          if (memcmp(ct, ex, 16) != 0 || memcmp(dt, pt, 16) != 0) {
            logError("AES FAIL");
            ok = false;
          } else {
            logInfo("AES OK");
          }
        }

        // ── ✅ Тест Flash Key — ВНУТРИ блока проверок ─────────────────
        // Проверяем только если устройство уже было зарегистрировано.
        // Если ENROLLED_MARKER есть, но ключа нет — критическая ошибка.
        if (ok) {
          uint8_t enrolledMarker = eepromReadByte(FIRST_RUN_ADDR);

          if (enrolledMarker == ENROLLED_MARKER) {
            if (!flashKeyExists()) {
              logError("FLASH KEY MAGIC FAIL — enrolled but no key!");
              ok = false;  // ← теперь ok=false ДО смены состояния
            } else {
              logInfo("FLASH KEY MAGIC OK");
            }
          } else {
            logInfo("First run — flash key check skipped");
          }
        }

        // ── Итог — состояние меняется ОДИН РАЗ, ПОСЛЕ всех проверок ──
        if (ok) {
          logInfo("SELF TEST PASSED");
          currentState = ST_CHECK_FIRST_RUN;
        } else {
          logError("SELF TEST FAILED");
          currentState = ST_ERROR_STATE;
          errorStart = millis();
          errorTimerActive = true;
        }

        break;
      }

    case ST_CHECK_FIRST_RUN:
      {
        uint8_t fr = eepromReadByte(FIRST_RUN_ADDR);

        if (fr == ENROLLED_MARKER) {

          // Ключ НЕ загружаем здесь!
          memset(masterKey, 0, sizeof(masterKey));

          attempt = eepromReadByte(ATTEMPT_ADDR);
          block_time = eepromReadByte(BLOCK_TIME_ADDR);

          if (block_time >= MAX_BLOCK_TIME)
            currentState = ST_HARD_BLOCK;
          else
            currentState = ST_LOCKED;
        } else {
          currentState = ST_ENROLL_MODE;
        }

        break;
      }

    case ST_ENROLL_MODE:
      {
        readScannerTerminal();
        if (!scanLineRdy) break;
        scanLineRdy = false;
        uint8_t len = parseScanLine(scanLineBuf);
        if (len == 1 && r503Buf[0] == 0x55) {
          if (r503AutoEnroll(0x0000, 5, 0x01)) {
            generateMasterKey();
            if (!saveKeyToFlash()) {
              currentState = ST_ERROR_STATE;
              errorStart = millis();
              errorTimerActive = true;
              break;
            }
            eepromWriteByte(FIRST_RUN_ADDR, ENROLLED_MARKER);
            currentState = ST_LOCKED;
          }
        }
        break;
      }

    case ST_LOCKED:
      break;

      // ============================================================
      // ИСПРАВЛЕНИЕ 1 (часть 2): ST_WAIT_AUTH
      // r503AutoIdentify теперь сам повторяет запрос при ошибке,
      // поэтому из ST_WAIT_AUTH мы вызываем его один раз.
      // Счётчик попыток увеличивается только при полном таймауте
      // (пользователь не приложил палец вообще за отведённое время).
      // ============================================================
    case ST_WAIT_AUTH:
      {
        // 1. Отправляем запрос
        if (!authInProgress) {

          uint8_t p[8] = {
            R503_CMD_AUTOIDENTIFY,
            0x03,
            0, 0, 0, 0,
            120,
            0
          };

          r503SendPacket(R503_PKT_CMD, p, 8);

          authInProgress = true;

          // ✅ Ждём ответ ОДИН раз
          uint8_t cc = 0xFF;

          if (!r503ReceiveACK(&cc, 120000)) {
            // timeout считаем неудачей
            cc = 0xFF;
          }

          authInProgress = false;

          if (cc == R503_OK) {

            attempt = 0;
            block_time = 0;
            eepromWriteByte(ATTEMPT_ADDR, 0);
            eepromWriteByte(BLOCK_TIME_ADDR, 0);

            if (!loadKeyFromFlash()) {
              currentState = ST_ERROR_STATE;
              break;
            }

            sessStart = millis();
            currentState = ST_SESSION_ACTIVE;
          } else {

            attempt++;
            eepromWriteByte(ATTEMPT_ADDR, attempt);

            if (attempt >= MAX_ATTEMPT) {

              attempt = 0;
              eepromWriteByte(ATTEMPT_ADDR, 0);

              block_time++;
              eepromWriteByte(BLOCK_TIME_ADDR, block_time);

              clearMasterKeyFromRAM();

              if (block_time >= MAX_BLOCK_TIME)
                currentState = ST_HARD_BLOCK;
              else {
                blockStart = millis();
                currentState = ST_TEMP_BLOCK;
              }
            }
          }
        }

        break;
      }

    case ST_TEMP_BLOCK:
      if (millis() - blockStart >= TBLOCK) {
        clearMasterKeyFromRAM();
        currentState = ST_LOCKED;
      }
      break;

    case ST_HARD_BLOCK:
      if (!hardBlockNotified) {
        clearMasterKeyFromRAM();
        transport_writeln("[ALERT] DEVICE HARD BLOCKED");
        transport_writeln("[ALERT] Use FACTORY_RESET or hold button 3s");
        hardBlockNotified = true;
      }
      break;

    case ST_SESSION_ACTIVE:
      if (millis() - sessStart >= STIMEOUT) currentState = ST_SESSION_TIMEOUT;
      break;

    case ST_PROCESS_CMD:
      runCmd(g_activeCmd);
      memset(g_activeCmd, 0, sizeof(g_activeCmd));
      currentState = g_cmdNeedHID ? ST_HID_OUTPUT : ST_SESSION_ACTIVE;
      break;

    case ST_HID_OUTPUT:
      {
        char svc[17] = { 0 };
        char l[17] = { 0 };
        char p[17] = { 0 };

        if (selRec >= 0 && getRecord(selRec, svc, l, p)) {

#if SIMULATION_MODE
          SerialPC.print("[HID] Login: ");
          transport_writeln(l);
          SerialPC.print("[HID] Pass: ");
          transport_writeln(p);
#else
          usbTypeString(l);
          usbPressKey(KEY_TAB);
          usbTypeString(p);
          usbPressKey(KEY_ENTER);
#endif
        }

        memset(l, 0, sizeof(l));
        memset(p, 0, sizeof(p));

        selRec = -1;
        sessStart = millis();
        currentState = ST_SESSION_ACTIVE;
        break;
      }

    case ST_SESSION_TIMEOUT:
      selRec = -1;
      clearMasterKeyFromRAM();

      currentState = ST_LOCKED;
      break;

    case ST_FACTORY_RESET:
      doFactoryReset();
      break;

    case ST_ERROR_STATE:
      if (errorTimerActive && (millis() - errorStart >= 60000UL)) {
        logInfo("Auto recovery");
        errorTimerActive = false;
        currentState = ST_INIT;
      }
      break;
  }

  delay(1);
}