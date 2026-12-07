/**
 * Copyright 2021, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Gracht Testing Suite
 * - Implementation of various test programs that verify behaviour of libgracht
 */

#include <errno.h>
#include <gracht/link/socket.h>
#include <gracht/client.h>
#include <stdio.h>
#include <string.h>

#include "test_utils_service_client.h"

extern int init_client_with_socket_link(gracht_client_t** clientOut);

static volatile int g_eventsReceived = 0;

static void OnMyEvent(gracht_client_t* client, void* context, const int n)
{
    (void)client;
    (void)context;
    printf("myevent: %i\n", n);
    g_eventsReceived++;
}

static const struct test_utils_client_events g_events = {
    .myevent = OnMyEvent
};

int main(void)
{
    gracht_client_t* client;
    int              code;

    // create client
    code = init_client_with_socket_link(&client);
    if (code) {
        return code;
    }

    // register the event table
    if (test_utils_client_register(client, &g_events)) {
        printf("gracht_client: failed to register the event table %i\n", errno);
        gracht_client_shutdown(client);
        return -1;
    }

    // run test
    code = 50;
    
    test_utils_get_event(client, NULL, code);
    while (g_eventsReceived != code) {
        gracht_client_wait_message(client, NULL, GRACHT_MESSAGE_BLOCK);
    }
    
    printf("gracht_client: recieved event count %i\n", g_eventsReceived);
    gracht_client_shutdown(client);
    return 0;
}
