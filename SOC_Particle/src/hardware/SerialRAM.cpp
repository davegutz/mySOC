/*
  SerialRAM.cpp
  Very simple class to interface with Microchip's 4K/16K I2C Serial EERAM
  (47L04, 47C04, 47L16 and 47C16) chips

  This example code is licensed under CC BY 4.0.
  Please see https://creativecommons.org/licenses/by/4.0/

  modified 6th August 2017
  by Tony Pottier
  https://idyl.io

*/

#include "SerialRAM.h"

#include <Wire.h>
#include <stdint.h>

///< summary>
///	Initialize the RAM chip with the given A0 and A1 values.
///	<param name="A0">A0 value (logic 0 or 1) of the RAM chip you want
///	to address. Default value 0.</param>
///	<param name="A1">A1 value (logic 0 or 1) of the RAM chip you want
///	to address. Default value 0.</param>
///</summary>
void SerialRAM::begin(const uint8_t a0, const uint8_t a1) {
  // build mask (only LSB of a0/a1 are valid address pins)
  uint8_t mask = ((a0 & 1u) << 1) | (a1 & 1u);
  mask <<= 1;

  // save registers addresses
  this->SRAM_REGISTER = uint8_t(0x50u | mask);
  this->CONTROL_REGISTER = uint8_t(0x18u | mask);

// Arduino I2C lib
#if !defined(HDWE_BARE)
  Wire.begin();
#endif
}

///< summary>
///	Write the given byte "value" at the 16 bit address "address".
///		47x16 chips valid addresses range from 0x0000 to 0x07FF
///		47x04 chips valid addresses range from 0x0000 to 0x01FF
///		<param name="address">16 bit address</param>
///		<param name="value">value (byte) to be written</param>
///		<returns>0:success, 1:data too long to fit in transmit
///		buffer, 2 : received NACK on transmit of address,
///		3 : received NACK on transmit of data, 4 : other error
///		</returns>
///</summary>
uint8_t SerialRAM::write(const uint16_t address, const uint8_t value) {
  if (address > MAX_EERAM) return 4;
#if !defined(HDWE_BARE)
  Wire.beginTransmission(this->SRAM_REGISTER);
  Wire.write((uint8_t)(address >> 8));
  Wire.write((uint8_t)(address & 0xFF));
  Wire.write(value);
  return Wire.endTransmission();
#else
  return 0;
#endif
}

///< summary>
///	Read the byte "value" located at the 16 bit address "address".
///		47x16 chips valid addresses range from 0x0000 to 0x07FF
///		47x04 chips valid addresses range from 0x0000 to 0x01FF
///		<param name="address">16 bit address</param>
///		<returns>value (byte) read at the address</returns>
///</summary>
uint8_t SerialRAM::read(const uint16_t address) {
  uint8_t buffer = 0;
  if (address > MAX_EERAM) return 0;

#if !defined(HDWE_BARE)
  Wire.beginTransmission(this->SRAM_REGISTER);
  Wire.write((uint8_t)(address >> 8));
  Wire.write((uint8_t)(address & 0xFF));
  if (Wire.endTransmission() != 0) return 0;

  if (Wire.requestFrom(this->SRAM_REGISTER, (uint8_t)1) == 1 &&
      Wire.available()) {
    buffer = Wire.read();
  }
#endif

  return buffer;
}

uint8_t SerialRAM::readControlRegister() {
  uint8_t buffer = 0x80;

#if !defined(HDWE_BARE)
  Wire.beginTransmission(this->CONTROL_REGISTER);
  Wire.write(0x00);  // status register
  if (Wire.endTransmission() != 0) return buffer;

  if (Wire.requestFrom(this->CONTROL_REGISTER, (uint8_t)1) == 1 &&
      Wire.available()) {
    buffer = Wire.read();
  }
#else
  buffer = 0;
#endif

  return buffer;
}

///< summary>
///	De/Activate the "AutoStore" to EEPROM functionnality of the RAM
///	when power is lost.
///		<param name="value">Set to true to activate, false
///otherwise</param>
///</summary>
void SerialRAM::setAutoStore(const bool value) {
#if !defined(HDWE_BARE)
  uint8_t buffer = this->readControlRegister();
  buffer = value ? buffer | 0x02 : buffer & 0xfd;
  Wire.beginTransmission(this->CONTROL_REGISTER);
  Wire.write(0x00);  // status register
  Wire.write(buffer);
  Wire.endTransmission();
#endif
}

///< summary>
///	De/Activate the "AutoStore" to EEPROM functionnality of the RAM
///	when power is lost.
///		<returns>true of auto store is active</return>
///</summary>
bool SerialRAM::getAutoStore() {
  uint8_t buffer = this->readControlRegister();
  return buffer & 0x02;
}

///< summary>
///	Write the array of bytes "values" at the 16 bit address "address".
///		47x16 chips valid addresses range from 0x0000 to 0x07FF
///		47x04 chips valid addresses range from 0x0000 to 0x01FF
///		<param name="address">16 bit address</param>
///		<param name="values">values (bytes) to be written</param>
///		<returns>0:success, 1:data too long to fit in transmit
///		buffer, 2 : received NACK on transmit of address,
///		3 : received NACK on transmit of data, 4 : other error
///		</returns>
///</summary>
uint8_t SerialRAM::write(const uint16_t address, const uint8_t* values,
                         const uint16_t size) {
  if (values == nullptr || size == 0) return 0;
  if ((uint32_t)address + (uint32_t)size > (uint32_t)MAX_EERAM + 1u) return 4;

#if !defined(HDWE_BARE)
  constexpr uint16_t MAX_I2C_CHUNK = 30;  // 32-byte Wire buffer minus 2-byte addr
  uint16_t offset = 0;
  while (offset < size) {
    uint16_t chunk = size - offset;
    if (chunk > MAX_I2C_CHUNK) chunk = MAX_I2C_CHUNK;
    uint16_t addr = address + offset;
    Wire.beginTransmission(this->SRAM_REGISTER);
    Wire.write((uint8_t)(addr >> 8));
    Wire.write((uint8_t)(addr & 0xFF));
    Wire.write(values + offset, chunk);
    uint8_t rc = Wire.endTransmission();
    if (rc != 0) return rc;
    offset += chunk;
  }
#endif
  return 0;
}

///< summary>
///	Read "size" number of bytes into "values" array located at the
///	16 bit address "address".
///		Make sure values is big enough to contain all data or a
///		segfault will occur.
///		<param name="address">16 bit starting address of
///		the data</param>
///		<param name="values">array to be used to store the
///		data</param>
///		<param name="size">number of bytes to retrieve</param>
///</summary>
void SerialRAM::read(const uint16_t address, uint8_t* values,
                     const uint16_t size) {
  if (values == nullptr || size == 0) return;
  for (uint16_t i = 0; i < size; i++) values[i] = 0;
  if ((uint32_t)address + (uint32_t)size > (uint32_t)MAX_EERAM + 1u) return;

#if !defined(HDWE_BARE)
  constexpr uint16_t MAX_I2C_CHUNK = 32;
  uint16_t offset = 0;
  while (offset < size) {
    uint16_t chunk = size - offset;
    if (chunk > MAX_I2C_CHUNK) chunk = MAX_I2C_CHUNK;
    uint16_t addr = address + offset;
    Wire.beginTransmission(this->SRAM_REGISTER);
    Wire.write((uint8_t)(addr >> 8));
    Wire.write((uint8_t)(addr & 0xFF));
    if (Wire.endTransmission() != 0) return;

    uint16_t got = Wire.requestFrom(this->SRAM_REGISTER, (uint8_t)chunk);
    for (uint16_t i = 0; i < got && Wire.available(); i++) {
      values[offset + i] = Wire.read();
    }
    offset += chunk;
  }
#endif
}
