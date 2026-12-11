/* Device contract shared by the virtual bus and its clients. */
#ifndef EKO_PROTO_H
#define EKO_PROTO_H

#define EKO_I2C_PATH       "/dev/i2c0"
#define EKO_CAN_RX_PATH    "/dev/can0/rx0"
#define EKO_CAN_TX_PATH    "/dev/can0/tx0"
#define EKO_CTL_DIR        "/dev/eko"      /* one control node per device */
#define EKO_SUPERVISOR     "ctl"            /* ekod's own control node */
#define EKO_I2C_MAX_DATA   256u    /* payload bytes per transaction */

/* IMU, register-compatible with the basic MPU-6050 data registers. */
#define IMU_ADDR            0x68u
#define IMU_REG_ACCEL_XOUT  0x3Bu   /* 7 big-endian int16: ax ay az temp gx gy gz */
#define IMU_REG_WHO_AM_I    0x75u
#define IMU_WHO_AM_I_VALUE  0x68u
#define IMU_BURST_LEN       14u
#define IMU_LSB_PER_G       16384.0
#define IMU_LSB_PER_DPS     131.0

/* Temperature sensor, TMP102 register layout. */
#define TEMP_ADDR           0x48u
#define TEMP_REG_VALUE      0x00u   /* 12-bit value, left-justified, big-endian */
#define TEMP_REG_CONFIG     0x01u
#define TEMP_REG_TLOW       0x02u
#define TEMP_REG_THIGH      0x03u
#define TEMP_C_PER_LSB      0.0625

/* CAN frame published by demo-ecu at 10 Hz, big-endian: state, diagnosis,
 * int16 acceleration in mg, int16 temperature in 0.01 C, uint16 sequence. */
#define ECU_CAN_ID          0x100u
#define ECU_CAN_LEN         8u
#define ECU_STATE_NAMES     { "OK", "DEGRADED", "SAFE" }

#endif
