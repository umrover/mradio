/***********************************************************************************************//**
 * \file cy_network_buffer_lwip.c
 *
 * \brief
 * Basic set of APIs for dealing with network packet buffers. This is used by WHD
 * for relaying data between the network stack and the connectivity chip.
 *
 ***************************************************************************************************
 * \copyright
 * Copyright 2018-2022 Cypress Semiconductor Corporation (an Infineon company) or
 * an affiliate of Cypress Semiconductor Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 **************************************************************************************************/

#include <stdlib.h>
#include "cy_network_buffer.h"
#include "cy_utils.h"
#include "cyhal_system.h"
#include "lwip/pbuf.h"

#define  SDIO_BLOCK_SIZE (64U)

// mradio: the 16 frame queue plus those waiting on bus credits, 61 held at once ran the heap dry under a flood
#define WIFI_TX_FRAMES_MAX (24U)
// mradio: unused by lwIP, marks a frame cy_wifi_tx_frame_copy counted, whichever path WHD frees it on
#define PBUF_FLAG_WIFI_TX_COUNTED (0x80U)

static uint32_t wifi_tx_frames_held = 0;


//--------------------------------------------------------------------------------------------------
// cy_wifi_tx_frame_copy
//--------------------------------------------------------------------------------------------------
struct pbuf* cy_wifi_tx_frame_copy(const struct pbuf* frame)
{
    uint32_t held = __atomic_load_n(&wifi_tx_frames_held, __ATOMIC_RELAXED);
    do
    {
        if (held >= WIFI_TX_FRAMES_MAX)
        {
            return NULL;
        }
    } while (!__atomic_compare_exchange_n(&wifi_tx_frames_held, &held, held + 1U, true,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));

    struct pbuf* copy = pbuf_alloc(PBUF_LINK, frame->tot_len, PBUF_RAM);
    if (copy == NULL)
    {
        (void)__atomic_fetch_sub(&wifi_tx_frames_held, 1U, __ATOMIC_RELAXED);
        return NULL;
    }
    (void)pbuf_copy(copy, frame);
    copy->flags = frame->flags | PBUF_FLAG_WIFI_TX_COUNTED;
    return copy;
}

uint32_t cy_wifi_tx_frames_held(void)
{
    return __atomic_load_n(&wifi_tx_frames_held, __ATOMIC_RELAXED);
}

// mradio: the Ethernet bridge overrides this to refill the queue as soon as WHD frees a slot
__attribute__((weak)) void cy_wifi_tx_frame_released(void)
{
}


//--------------------------------------------------------------------------------------------------
// cy_buffer_pool_init
//--------------------------------------------------------------------------------------------------
whd_result_t cy_buffer_pool_init(void* tx_packet_pool, void* rx_packet_pool)
{
    CY_UNUSED_PARAMETER(tx_packet_pool);
    CY_UNUSED_PARAMETER(rx_packet_pool);

    /*
     * Not used for LwIP.
     */

    return WHD_SUCCESS;
}


//--------------------------------------------------------------------------------------------------
// cy_host_buffer_get
//--------------------------------------------------------------------------------------------------
whd_result_t cy_host_buffer_get(whd_buffer_t* buffer, whd_buffer_dir_t direction,
                                uint16_t size, uint32_t timeout_ms)
{
    struct pbuf* p = NULL;
    uint32_t counter = 0;

    do
    {
        counter++;
        if (direction == WHD_NETWORK_TX)
        {
            // mradio: from the heap, since an ioctl waits forever on lwIP's shared pool and Wi-Fi must not drain it
            p = pbuf_alloc(PBUF_RAW, size, PBUF_RAM);
        }
        else
        {
            // Increase allocation size to ensure the SDIO can write fully aligned blocks for
            // best throughput performance
            p = pbuf_alloc(PBUF_RAW, size + SDIO_BLOCK_SIZE, PBUF_RAM);
            if (p != NULL)
            {
                p->len      = size;
                p->tot_len -= SDIO_BLOCK_SIZE;
            }
        }

        if (NULL == p)
        {
            cyhal_system_delay_ms(1);
        }
    } while ((NULL == p) && (counter <= timeout_ms));

    if (p != NULL)
    {
        *buffer = p;
        return WHD_SUCCESS;
    }
    else
    {
        return WHD_BUFFER_ALLOC_FAIL;
    }
}


//--------------------------------------------------------------------------------------------------
// cy_buffer_release
//--------------------------------------------------------------------------------------------------
void cy_buffer_release(whd_buffer_t buffer, whd_buffer_dir_t direction)
{
    CY_UNUSED_PARAMETER(direction);
    struct pbuf* p = (struct pbuf*)buffer;
    if ((p->flags & PBUF_FLAG_WIFI_TX_COUNTED) != 0U)
    {
        (void)__atomic_fetch_sub(&wifi_tx_frames_held, 1U, __ATOMIC_RELAXED);
        cy_wifi_tx_frame_released();
    }
    (void)pbuf_free(p);
}


//--------------------------------------------------------------------------------------------------
// cy_buffer_get_current_piece_data_pointer
//--------------------------------------------------------------------------------------------------
uint8_t* cy_buffer_get_current_piece_data_pointer(whd_buffer_t buffer)
{
    CY_ASSERT(buffer != NULL);
    struct pbuf* pbuffer= (struct pbuf*)buffer;
    return (uint8_t*)pbuffer->payload;
}


//--------------------------------------------------------------------------------------------------
// cy_buffer_get_current_piece_size
//--------------------------------------------------------------------------------------------------
uint16_t cy_buffer_get_current_piece_size(whd_buffer_t buffer)
{
    CY_ASSERT(buffer != NULL);
    struct pbuf* pbuffer = (struct pbuf*)buffer;
    return (uint16_t)pbuffer->len;
}


//--------------------------------------------------------------------------------------------------
// cy_buffer_set_size
//--------------------------------------------------------------------------------------------------
whd_result_t cy_buffer_set_size(whd_buffer_t buffer, uint16_t size)
{
    CY_ASSERT(buffer != NULL);
    struct pbuf* pbuffer = (struct pbuf*)buffer;

    /* mradio: a pbuf does not record its capacity, so only shrinking one unchained pbuf is safe */
    if ((pbuffer->next != NULL) || (size > pbuffer->len))
    {
        return WHD_BUFFER_SIZE_SET_ERROR;
    }

    pbuffer->tot_len = size;
    pbuffer->len     = size;

    return CY_RSLT_SUCCESS;
}


//--------------------------------------------------------------------------------------------------
// cy_buffer_add_remove_at_front
//--------------------------------------------------------------------------------------------------
whd_result_t cy_buffer_add_remove_at_front(whd_buffer_t* buffer, int32_t add_remove_amount)
{
    CY_ASSERT(buffer != NULL);
    struct pbuf** pbuffer = (struct pbuf**)buffer;

    if ((u8_t)0 != pbuf_header(*pbuffer, (s16_t)(-add_remove_amount)))
    {
        return WHD_BUFFER_POINTER_MOVE_ERROR;
    }

    return WHD_SUCCESS;
}
