/*
 * rail.h - display helpers shared by the CLI, GUI and stress tester.
 */
#ifndef CLIENT_RAIL_H
#define CLIENT_RAIL_H

#include "protocol.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

/* Station number "1".."7" or English name (any case); 0 if unknown. */
static inline uint8_t rail_station(const char *s)
{
    if (!s)
        return 0;
    char *end;
    long n = strtol(s, &end, 10);
    if (*s && !*end)
        return ctp_station_valid((uint8_t)n) && n <= 255 ? (uint8_t)n : 0;
    for (uint8_t id = 1; id <= CTP_STATION_COUNT; id++)
        if (!strcasecmp(s, ctp_station_name(id)))
            return id;
    return 0;
}

/* Minutes after midnight as "HH:MM"; the next day gets "+1" (1500 -> "01:00+1"). */
static inline const char *rail_time(uint16_t min, char buf[16])
{
    unsigned days = min / 1440u, m = min % 1440u;
    if (days)
        snprintf(buf, 16, "%02u:%02u+%u", m / 60u, m % 60u, days);
    else
        snprintf(buf, 16, "%02u:%02u", m / 60u, m % 60u);
    return buf;
}

/* YYYYMMDD as "YYYY-MM-DD". */
static inline const char *rail_date(uint32_t d, char buf[16])
{
    snprintf(buf, 16, "%04u-%02u-%02u", d / 10000u, d / 100u % 100u, d % 100u);
    return buf;
}

/* Seat as "1A" (row and letter); the car is shown separately. */
static inline const char *rail_seat(const ctp_seat_t *s, char buf[8])
{
    snprintf(buf, 8, "%u%c", s->row, s->seat);
    return buf;
}

#endif /* CLIENT_RAIL_H */
