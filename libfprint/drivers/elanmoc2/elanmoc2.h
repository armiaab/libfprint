/*
 * Driver for ELAN Match-On-Chip sensors
 * Copyright (C) 2021-2023 Davide Depau <davide@depau.eu>
 *
 * Based on original reverse-engineering work by Davide Depau. The protocol has
 * been reverse-engineered from captures of the official Windows driver, and by
 * testing commands on the sensor with a multiplatform Python prototype driver:
 * https://github.com/depau/Elan-Fingerprint-0c4c-PoC/
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#pragma once

// Stdlib includes
#include <stdbool.h>

// Library includes
#include <libusb.h>

// Local includes
#include "fpi-device.h"
#include "fpi-ssm.h"

#define ELANMOC2_DRIVER_FULLNAME "ELAN Match-on-Chip 2"
#define ELANMOC2_VEND_ID 0x04f3

#define ELANMOC2_ENROLL_TIMES 8
#define ELANMOC2_CMD_MAX_LEN 2
#define ELANMOC2_MAX_PRINTS 10
#define ELANMOC2_MAX_RETRIES 3

// USB parameters
#define ELANMOC2_EP_CMD_OUT (0x1 | FPI_USB_ENDPOINT_OUT)
#define ELANMOC2_EP_CMD_IN (0x3 | FPI_USB_ENDPOINT_IN)
#define ELANMOC2_EP_MOC_CMD_IN (0x4 | FPI_USB_ENDPOINT_IN)
#define ELANMOC2_USB_SEND_TIMEOUT 10000
#define ELANMOC2_USB_RECV_TIMEOUT 10000
/* Commands that block until the user touches the sensor must never time out;
 * they are aborted through the driver cancellable instead. */
#define ELANMOC2_USB_WAIT_FINGER_TIMEOUT 0
/* The sensor answers commands in well under 100ms, and only answers the abort
 * command when it actually had something to abort, so draining must give up
 * quickly instead of stalling every cancel and close. */
#define ELANMOC2_USB_DRAIN_TIMEOUT 300

// Response codes
#define ELANMOC2_RESP_MOVE_DOWN 0x41
#define ELANMOC2_RESP_MOVE_RIGHT 0x42
#define ELANMOC2_RESP_MOVE_UP 0x43
#define ELANMOC2_RESP_MOVE_LEFT 0x44
#define ELANMOC2_RESP_MAX_ENROLLED_REACHED 0xdd
#define ELANMOC2_RESP_SENSOR_DIRTY 0xfb
#define ELANMOC2_RESP_NOT_ENROLLED 0xfd
#define ELANMOC2_RESP_NOT_ENOUGH_SURFACE 0xfe

// Currently only one device is supported, but I'd like to future-proof this driver for any new contributions.
#define ELANMOC2_ALL_DEV 0
#define ELANMOC2_DEV_0C5E (1 << 0)

// Subtract the 2-byte header
#define ELANMOC2_USER_ID_MAX_LEN (cmd_finger_info.in_len - 2)
#define ELANMOC2_USER_ID_MAX_LEN_0C5E (cmd_finger_info.in_len - 3)

G_DECLARE_FINAL_TYPE (FpiDeviceElanMoC2, fpi_device_elanmoc2, FPI, DEVICE_ELANMOC2, FpDevice)

typedef struct elanmoc2_cmd
{
  unsigned char  cmd[ELANMOC2_CMD_MAX_LEN];
  gboolean       is_single_byte_command;
  int            out_len;
  int            in_len;
  int            ep_in;
  unsigned short devices;
  /* The sensor only answers this command once a finger has been presented.
   * Such commands are submitted without a timeout, are cancelled through
   * FpiDeviceElanMoC2.cmd_cancellable, and their reply is read by a dedicated
   * state machine state so that it can be re-armed after a system suspend. */
  gboolean       waits_for_finger;
  gboolean       ssm_not_required;
} Elanmoc2Cmd;


// Cancellable commands

static const Elanmoc2Cmd cmd_identify = {
  .cmd = {0xff, 0x03},
  .out_len = 3,
  .in_len = 2,
  .ep_in = ELANMOC2_EP_MOC_CMD_IN,
  .waits_for_finger = TRUE,
};

static const Elanmoc2Cmd cmd_enroll = {
  .cmd = {0xff, 0x01},
  .out_len = 7,
  .in_len = 2,
  .ep_in = ELANMOC2_EP_MOC_CMD_IN,
  .waits_for_finger = TRUE,
};


// Not cancellable / quick commands

static const Elanmoc2Cmd cmd_get_fw_ver = {
  .cmd = {0x19},
  .is_single_byte_command = TRUE,
  .out_len = 2,
  .in_len = 2,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_finger_info = {
  .cmd = {0xff, 0x12},
  .out_len = 4,
  .in_len = 64,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_get_enrolled_count = {
  .cmd = {0xff, 0x04},
  .out_len = 3,
  .in_len = 2,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_abort = {
  .cmd = {0xff, 0x02},
  .out_len = 3,
  .in_len = 2,
  .ep_in = ELANMOC2_EP_CMD_IN,
  .ssm_not_required = TRUE,
};

static const Elanmoc2Cmd cmd_commit = {
  .cmd = {0xff, 0x11},
  .out_len = 72,
  .in_len = 2,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_check_enroll_collision = {
  .cmd = {0xff, 0x10},
  .out_len = 3,
  .in_len = 3,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_delete = {
  .cmd = {0xff, 0x13},
  .out_len = 72,
  .in_len = 2,
  .ep_in = ELANMOC2_EP_CMD_IN,
};

static const Elanmoc2Cmd cmd_wipe_sensor = {
  .cmd = {0xff, 0x99},
  .out_len = 3,
  .in_len = 0,
  .ep_in = ELANMOC2_EP_CMD_IN,
};


enum IdentifyStates {
  IDENTIFY_GET_NUM_ENROLLED,
  IDENTIFY_CHECK_NUM_ENROLLED,
  IDENTIFY_IDENTIFY,
  IDENTIFY_WAIT_FINGER,
  IDENTIFY_GET_FINGER_INFO,
  IDENTIFY_CHECK_FINGER_INFO,
  /* Entered only while the system suspends; see elanmoc2_suspend(). It sits
   * past IDENTIFY_CHECK_FINGER_INFO so that the regular flow can never fall
   * into it. */
  IDENTIFY_SUSPENDED,
  IDENTIFY_NUM_STATES
};

enum EnrollStates {
  ENROLL_GET_NUM_ENROLLED,
  ENROLL_CHECK_NUM_ENROLLED,
  /* The eight counted stages */
  ENROLL_ENROLL,
  ENROLL_WAIT_FINGER,
  ENROLL_CHECK_ENROLLED,
  /* Duplicate handling, once the stages are done, so that it costs no press */
  ENROLL_COLLISION_CHECK,
  ENROLL_CHECK_COLLISION,
  ENROLL_COMMIT,
  ENROLL_CHECK_COMMITTED,
  ENROLL_NUM_STATES
};

enum DeleteStates {
  DELETE_GET_NUM_ENROLLED,
  DELETE_DELETE,
  DELETE_CHECK_DELETED,
  DELETE_NUM_STATES
};

enum ClearStorageStates {
  CLEAR_STORAGE_WIPE_SENSOR,
  CLEAR_STORAGE_GET_NUM_ENROLLED,
  CLEAR_STORAGE_CHECK_NUM_ENROLLED,
  CLEAR_STORAGE_NUM_STATES
};
