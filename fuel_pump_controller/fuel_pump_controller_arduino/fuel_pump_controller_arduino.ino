/*
 * Jaguar FPC - Bench/Test Firmware
 * Arduino Nano / ATmega328P
 *
 * A0 = Jaguar low-pressure fuel sensor
 * D2 = conditioned E38 fan request (active LOW by default)
 * D3 = Jaguar fan command via 1k to 2N2222 base, emitter grounded, collector to white/blue (Timer2 / OC2B)
 * D9 = Jaguar FPDM PWM command (Timer1 / OC1A)
 * The upstream hardware interlock controls fuel-pump power independently.
 *
 * IMPORTANT:
 * Confirm fan command voltage and polarity on the car before connection.
 * FPDM frequency/electrical interface still needs verification.
 */

#include <avr/wdt.h>

// Capture the reset cause and stop a previously enabled watchdog before setup().
uint8_t resetFlags __attribute__((section(".noinit")));

void captureResetFlags() __attribute__((naked, used, section(".init3")));
void captureResetFlags()
{
  resetFlags = MCUSR;
  MCUSR = 0;
  wdt_disable();
}

const byte PRESSURE_PIN = A0;
const byte FAN_ENABLE_PIN = 2;
const byte FAN_PWM_PIN = 3;
const byte FPDM_PIN     = 9;

const unsigned long USB_BAUD = 115200;
const uint16_t FPDM_PWM_TOP = (F_CPU / (8UL * 150UL)) - 1;

// Set HIGH for an active-high conditioned input with an external pull-down.
const byte FAN_ENABLE_LEVEL = LOW;
// FAN TEST: D2 is telemetry only. D3 HIGH pulls the fan line LOW.
// Timer2 phase-correct mode 5. Duty is D3 high time (white/blue LOW).
static_assert(F_CPU == 16000000UL, "Sweep requires 16 MHz Nano");
uint16_t fanHz = 0;
byte fanPercent = 91;

// Current Jaguar command assumptions
const float FPDM_OFF = 75.0;
// Calibrated from ADC 101 at 0 PSI and ADC 437.9 at 60.5 PSI.
const float PRESSURE_ADC_SLOPE = 0.17958;
const float PRESSURE_ADC_OFFSET = -18.137;
const float PRESSURE_ADC_MIN = 8.0;
const float PRESSURE_ADC_MAX = 600.0;
const float PRESSURE_TARGET_PSI = 58.0;
const float PRESSURE_SOFT_LIMIT_PSI = 59.0;
const float PRESSURE_HARD_LIMIT_PSI = 70.0;
const float FPDM_MIN = 5.0;
const unsigned long CONTROL_INTERVAL_MS = 20;
const float PRESSURE_BUILD_MIN_PSI = 10.0;
const unsigned long PRESSURE_BUILD_TIMEOUT_MS = 5000;

// Conservative PI tune based on the stable P-only bench response.
const float PID_KP = 1.5;
const float PID_KI = 0.25;
const float PID_KD = 0.0;
const float PID_TAU_SECONDS = 0.03;
const float FPDM_RISE_RATE_PER_SECOND = 12.5;

float currentDuty = FPDM_OFF;
float fpdmMax = 50.0;
float pressureADC = 0.0;
uint16_t pressureADCRawMin = 0;
uint16_t pressureADCRawMax = 0;
uint16_t supplyMillivolts = 5000;
float pressurePSI = 0.0;
bool pressureSensorValid = false;
bool overpressureLatched = false;
bool pressureBuildFaultLatched = false;
unsigned long lowPressureSince = 0;
unsigned long lastControlMillis = 0;

float pidProportional = 0.0;
float pidIntegrator = 0.0;
float pidDifferentiator = 0.0;
float pidOutput = 0.0;
float pidPreviousError = 0.0;
float pidPreviousMeasurement = 0.0;
bool pidInitialized = false;


byte fanInputLevel = HIGH;

void updateFanCommand()
{
  fanInputLevel = digitalRead(FAN_ENABLE_PIN);
}

void setFanHz(uint16_t hz, byte duty)
{
  if ((hz == fanHz && duty == fanPercent) || duty < 1 || duty > 99 || hz < 50 || hz > 500) return;
  // Mode 5, smallest prescaler with rounded TOP <= 255.
  const byte cs = hz >= 490 ? 4 : hz >= 245 ? 5 : hz >= 123 ? 6 : 7;
  const uint16_t scale = cs == 4 ? 64 : cs == 5 ? 128 : cs == 6 ? 256 : 1024;
  const unsigned long div = 2UL * scale * hz;
  const byte top = (F_CPU + div / 2) / div;
  const byte compare = (top * duty + 50U) / 100U;
  TCCR2B = 0;
  TCCR2A = 0;
  TCNT2 = 0;
  OCR2A = top;
  OCR2B = compare;
  TCCR2A = _BV(COM2B1) | _BV(WGM20);
  TCCR2B = _BV(WGM22) | cs;
  fanHz = hz;
  fanPercent = duty;
}

void setupFanPWM()
{
  pinMode(FAN_ENABLE_PIN, FAN_ENABLE_LEVEL == LOW ? INPUT_PULLUP : INPUT);
  TCCR2B = 0;
  TCCR2A = 0;
  pinMode(FAN_PWM_PIN, OUTPUT);
  setFanHz(140, 91);
}

// --------------------------------------------------
// Configure Timer1 / OC1A (D9) for 150 Hz Fast PWM
// --------------------------------------------------

void setupFPDMPWM()
{
  TCCR1A = 0;
  TCCR1B = 0;
  TCNT1  = 0;

  ICR1 = FPDM_PWM_TOP;
  OCR1A = 0;

  // Fast PWM, TOP = ICR1, non-inverting OC1A, prescaler = 8.
  TCCR1A = _BV(COM1A1) | _BV(WGM11);
  TCCR1B = _BV(WGM13) | _BV(WGM12) | _BV(CS11);
}


// --------------------------------------------------
// Set FPDM PWM duty
// --------------------------------------------------

void setFPDM(float duty)
{
  duty = constrain(duty, 0.0, 100.0);

  OCR1A = round(duty * (FPDM_PWM_TOP + 1UL) / 100.0);

  currentDuty = duty;
}

void resetPID()
{
  pidProportional = 0.0;
  pidIntegrator = 0.0;
  pidDifferentiator = 0.0;
  pidOutput = 0.0;
  pidPreviousError = 0.0;
  pidPreviousMeasurement = pressurePSI;
  pidInitialized = false;
  lastControlMillis = millis();
}

float updatePID(
  float setpoint,
  float measurement,
  float periodSeconds,
  float outputMin,
  float outputMax)
{
  float error = setpoint - measurement;

  if (!pidInitialized)
  {
    pidPreviousError = error;
    pidPreviousMeasurement = measurement;
    pidInitialized = true;
  }

  pidProportional = PID_KP * error;

  float previousIntegrator = pidIntegrator;
  pidIntegrator +=
    0.5 * PID_KI * periodSeconds * (error + pidPreviousError);

  pidDifferentiator =
    (-2.0 * PID_KD * (measurement - pidPreviousMeasurement) +
      (2.0 * PID_TAU_SECONDS - periodSeconds) * pidDifferentiator) /
    (2.0 * PID_TAU_SECONDS + periodSeconds);

  pidPreviousError = error;
  pidPreviousMeasurement = measurement;

  float output = pidProportional + pidIntegrator + pidDifferentiator;

  if (output < outputMin || output > outputMax)
  {
    pidIntegrator = previousIntegrator;
  }

  pidOutput = constrain(output, outputMin, outputMax);
  return pidOutput;
}

void handleSerialInput()
{
  // Accept one complete "Hz duty" pair only. Pump commands disabled.
  static uint16_t hz = 0, value = 0;
  static byte digits = 0;
  static bool invalid = false;
  for (byte budget = 16; budget && Serial.available(); --budget)
  {
    int c = Serial.read();
    if (c == '\r' || c == '\n')
    {
      if (!invalid && hz >= 50 && hz <= 500 && digits >= 1 && digits <= 2 && value >= 1 && value <= 99)
      {
        setFanHz(hz, (byte)value);
        Serial.print(F("PAIR "));
        Serial.print(fanHz);
        Serial.print(' ');
        Serial.println(fanPercent);
      }
      else if (invalid || digits || hz) Serial.println(F("Enter Hz duty"));
      hz = value = digits = 0;
      invalid = false;
    }
    else if (c == ' ' && !hz && digits >= 2 && value >= 50 && value <= 500)
    {
      hz = value;
      value = digits = 0;
    }
    else if (c >= '0' && c <= '9' && digits < 3)
    {
      value = value * 10 + c - '0';
      ++digits;
    }
    else invalid = true;
  }
}

uint16_t readSupplyMillivolts()
{
  // Measure the internal 1.1 V reference against AVcc.
  ADMUX = _BV(REFS0) | _BV(MUX3) | _BV(MUX2) | _BV(MUX1);
  delayMicroseconds(250);
  ADCSRA |= _BV(ADSC);

  while (bit_is_set(ADCSRA, ADSC))
  {
  }

  uint16_t reading = ADC;
  return reading == 0 ? 0 : 1125300UL / reading;
}

void updateSupplyVoltage()
{
  static unsigned long lastReading = 0;
  static bool hasReading = false;
  unsigned long now = millis();

  if (!hasReading || now - lastReading >= 1000)
  {
    supplyMillivolts = readSupplyMillivolts();
    lastReading = now;
    hasReading = true;
  }
}


// --------------------------------------------------
// Read and validate calibrated fuel pressure
// --------------------------------------------------

void updateFuelPressure()
{
  unsigned long total = 0;
  pressureADCRawMin = 1023;
  pressureADCRawMax = 0;

  // Discard the first conversion after measuring the internal reference.
  analogRead(PRESSURE_PIN);

  // Average 16 samples to reduce noise
  for (byte i = 0; i < 16; i++)
  {
    uint16_t sample = analogRead(PRESSURE_PIN);
    total += sample;
    pressureADCRawMin = min(pressureADCRawMin, sample);
    pressureADCRawMax = max(pressureADCRawMax, sample);
  }

  pressureADC = total / 16.0;
  bool readingValid =
    pressureADC >= PRESSURE_ADC_MIN &&
    pressureADC <= PRESSURE_ADC_MAX;

  if (!readingValid)
  {
    pressurePSI = 0.0;

    // Any sensor fault immediately commands the pump OFF.
    setFPDM(FPDM_OFF);
  }
  else
  {
    pressurePSI =
      PRESSURE_ADC_SLOPE * pressureADC + PRESSURE_ADC_OFFSET;
    pressurePSI = max(pressurePSI, 0.0);
  }

  pressureSensorValid = readingValid;
}


// --------------------------------------------------
// Automatic 58 PSI pressure control
// --------------------------------------------------

void updatePumpControl()
{
  if (fpdmMax == 0.0)
  {
    setFPDM(FPDM_OFF);
    resetPID();
    overpressureLatched = false;
    pressureBuildFaultLatched = false;
    lowPressureSince = 0;
    return;
  }

  if (!pressureSensorValid ||
      overpressureLatched ||
      pressureBuildFaultLatched)
  {
    setFPDM(FPDM_OFF);
    resetPID();
    return;
  }

  if (pressurePSI >= PRESSURE_HARD_LIMIT_PSI)
  {
    overpressureLatched = true;
    setFPDM(FPDM_OFF);
    resetPID();
    return;
  }

  unsigned long now = millis();

  if (currentDuty == FPDM_OFF)
  {
    setFPDM(FPDM_MIN);
    resetPID();
    lowPressureSince = 0;
    return;
  }

  if (currentDuty >= fpdmMax &&
      pressurePSI < PRESSURE_BUILD_MIN_PSI)
  {
    if (lowPressureSince == 0)
    {
      lowPressureSince = now;
    }
    else if (now - lowPressureSince >= PRESSURE_BUILD_TIMEOUT_MS)
    {
      pressureBuildFaultLatched = true;
      setFPDM(FPDM_OFF);
      resetPID();
      return;
    }
  }
  else
  {
    lowPressureSince = 0;
  }

  // Reduce to minimum early and track the integrator for a bumpless return
  // to closed-loop control. Reserve OFF for disabled/fault conditions.
  if (pressurePSI >= PRESSURE_SOFT_LIMIT_PSI)
  {
    float error = PRESSURE_TARGET_PSI - pressurePSI;
    pidProportional = PID_KP * error;
    pidDifferentiator = 0.0;
    pidIntegrator = constrain(
      FPDM_MIN - pidProportional,
      0.0,
      fpdmMax);
    pidOutput = FPDM_MIN;
    pidPreviousError = error;
    pidPreviousMeasurement = pressurePSI;
    pidInitialized = true;
    lastControlMillis = now;
    setFPDM(FPDM_MIN);
    return;
  }

  unsigned long elapsedMillis = now - lastControlMillis;

  if (elapsedMillis < CONTROL_INTERVAL_MS)
  {
    return;
  }

  lastControlMillis = now;

  float periodSeconds = elapsedMillis / 1000.0;
  float previousIntegrator = pidIntegrator;
  float command = updatePID(
    PRESSURE_TARGET_PSI,
    pressurePSI,
    periodSeconds,
    0.0,
    fpdmMax);

  command = max(command, FPDM_MIN);

  // Limit command increases so delayed pump response cannot create a large
  // pressure overshoot. Reductions remain immediate.
  if (command > currentDuty)
  {
    float maximumIncrease = FPDM_RISE_RATE_PER_SECOND * periodSeconds;
    float maximumCommand = currentDuty + maximumIncrease;

    if (command > maximumCommand)
    {
      // The slew limiter is actuator saturation too; do not integrate while
      // the requested output cannot be applied.
      pidIntegrator = previousIntegrator;
      pidOutput = constrain(
        pidProportional + pidIntegrator + pidDifferentiator,
        0.0,
        fpdmMax);
      command = max(pidOutput, FPDM_MIN);
    }

    command = min(command, maximumCommand);
  }

  setFPDM(command);
}


// --------------------------------------------------
// JSON Lines output
// --------------------------------------------------

void writeTelemetry(Print &output)
{
  output.print(F("{\"type\":\"telemetry\",\"millis\":"));
  output.print(millis());
  output.print(F(",\"adc\":"));
  output.print(pressureADC, 1);
  output.print(F(",\"adcRawMin\":"));
  output.print(pressureADCRawMin);
  output.print(F(",\"adcRawMax\":"));
  output.print(pressureADCRawMax);
  output.print(F(",\"adcValidMin\":"));
  output.print(PRESSURE_ADC_MIN, 0);
  output.print(F(",\"adcValidMax\":"));
  output.print(PRESSURE_ADC_MAX, 0);
  output.print(F(",\"sensorVolts\":"));
  output.print(pressureADC * supplyMillivolts / 1023000.0, 3);
  output.print(F(",\"vccVoltsApprox\":"));
  output.print(supplyMillivolts / 1000.0, 3);
  output.print(F(",\"pressurePsi\":"));
  output.print(pressurePSI, 1);
  output.print(F(",\"sensorValid\":"));
  output.print(pressureSensorValid ? F("true") : F("false"));
  output.print(F(",\"sensorFault\":\""));

  if (pressureADC < PRESSURE_ADC_MIN)
  {
    output.print(F("signal_low"));
  }
  else if (pressureADC > PRESSURE_ADC_MAX)
  {
    output.print(F("signal_high"));
  }
  else
  {
    output.print(F("none"));
  }

  output.print(F("\""));
  output.print(F(",\"d2Raw\":"));
  output.print(fanInputLevel == HIGH ? F("true") : F("false"));
  output.print(F(",\"fanEnabled\":"));
  output.print(fanInputLevel == FAN_ENABLE_LEVEL ? F("true") : F("false"));
  output.print(F(",\"fanPairManual\":true,\"fanDuty\":"));
  output.print(fanPercent);
  output.print(F(",\"fanTargetHz\":"));
  output.print(fanHz);
  output.print(F(",\"pumpEnabled\":"));
  // Software permission only; the Nano cannot sense the upstream hardware interlock.
  output.print(fpdmMax > 0 && pressureSensorValid && !overpressureLatched &&
               !pressureBuildFaultLatched ? F("true") : F("false"));
  output.print(F(",\"fpdmMax\":"));
  output.print(fpdmMax, 0);
  output.print(F(",\"overpressureLatched\":"));
  output.print(overpressureLatched ? F("true") : F("false"));
  output.print(F(",\"pressureBuildFault\":"));
  output.print(pressureBuildFaultLatched ? F("true") : F("false"));
  output.print(F(",\"fpdmDuty\":"));
  output.print(currentDuty, 1);
  output.print(F(",\"pidKp\":"));
  output.print(PID_KP, 3);
  output.print(F(",\"pidKi\":"));
  output.print(PID_KI, 3);
  output.print(F(",\"pidKd\":"));
  output.print(PID_KD, 3);
  output.print(F(",\"fpdmRiseRate\":"));
  output.print(FPDM_RISE_RATE_PER_SECOND, 1);
  output.print(F(",\"pidP\":"));
  output.print(pidProportional, 2);
  output.print(F(",\"pidI\":"));
  output.print(pidIntegrator, 2);
  output.print(F(",\"pidD\":"));
  output.print(pidDifferentiator, 2);
  output.print(F(",\"pidOutput\":"));
  output.print(pidOutput, 2);
  output.println(F("}"));
}

// --------------------------------------------------
// Setup
// --------------------------------------------------

void setup()
{
  pinMode(PRESSURE_PIN, INPUT);
  pinMode(FPDM_PIN, OUTPUT);

  setupFPDMPWM();

  // Start with pump commanded OFF
  setFPDM(FPDM_OFF);
  setupFanPWM();

  Serial.begin(USB_BAUD);

  delay(500);

  Serial.println(
    F("{\"type\":\"status\",\"status\":\"ready\","
      "\"control\":\"auto\",\"targetPsi\":58.0,\"hardLimitPsi\":70.0,"
      "\"fpdmMax\":50,\"fpdmCommand\":\"disabled\","
      "\"usbBaud\":115200,\"fanEnablePin\":2,\"fanPwmPin\":3}")
  );

  // Reboot if the main loop stops completing for two seconds.
  wdt_reset();
  wdt_enable(WDTO_2S);
}


// --------------------------------------------------
// Main loop
// --------------------------------------------------

void loop()
{
  updateFanCommand();
  handleSerialInput();
  updateSupplyVoltage();
  updateFuelPressure();
  updatePumpControl();


  // --------------------------
  // Print sensor data
  // --------------------------

  static unsigned long lastPrint = 0;

  if (millis() - lastPrint >= 250)
  {
    lastPrint = millis();

    writeTelemetry(Serial);
  }

  wdt_reset();
}
