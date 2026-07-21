/*
 * bt_app_core.h - Bluetooth work-dispatcher (verbatim from the ESP-IDF
 * classic_bt/a2dp_source example, SPDX Unlicense OR CC0-1.0). Marshals GAP/A2DP
 * callback work onto a single application task so the profile state machine runs
 * outside the Bluedroid callback context. Used by esp_link_bt.c.
 */

#ifndef __BT_APP_CORE_H__
#define __BT_APP_CORE_H__

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

/* log tag */
#define BT_APP_CORE_TAG             "BT_APP_CORE"

/* signal for dispatcher */
#define BT_APP_SIG_WORK_DISPATCH    (0x01)

/**
 * @brief    handler for the dispatched work
 *
 * @param [in] event  message event id
 * @param [in] param  pointer to the parameter
 */
typedef void (* bt_app_cb_t) (uint16_t event, void *param);

/* message to be sent */
typedef struct {
    uint16_t             sig;      /*!< signal to bt_app_task */
    uint16_t             event;    /*!< message event id */
    bt_app_cb_t          cb;       /*!< context switch callback */
    void                 *param;   /*!< parameter area needs to be last */
} bt_app_msg_t;

/**
 * @brief    parameter deep-copy function to be customized
 *
 * @param [in] p_dest  pointer to the destination
 * @param [in] p_src   pointer to the source
 * @param [in] len     data length in byte
 */
typedef void (* bt_app_copy_cb_t) (void *p_dest, void *p_src, int len);

/**
 * @brief    work dispatcher for the application task
 */
bool bt_app_work_dispatch(bt_app_cb_t p_cback, uint16_t event, void *p_params, int param_len, bt_app_copy_cb_t p_copy_cback);

/**
 * @brief    start up the application task
 */
void bt_app_task_start_up(void);

/**
 * @brief    shut down the application task
 */
void bt_app_task_shut_down(void);

#endif /* __BT_APP_CORE_H__ */
