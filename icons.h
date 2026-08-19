/*
 * icons.h
 *
 * Declarações e macros para os ícones meteorológicos renderizados pela
 * fonte LVGL wi_weather_18 (Weather Icons, 18 px, 4 bpp).
 *
 * Cada macro expande para uma string UTF-8 de 3 bytes que representa o
 * codepoint do glifo correspondente no Private Use Area (U+F0xx).
 */

#ifndef ICONS_H
#define ICONS_H

#include "lvgl.h"

// Fonte de ícones meteorológicos (definida em wi_weather_18.c)
LV_FONT_DECLARE(wi_weather_18);

// ===================== Dia =====================
#define WI_DAY_SUNNY          "\xEF\x80\x8D"   // U+F00D  wi-day-sunny           – céu limpo
#define WI_DAY_CLOUDY         "\xEF\x80\x82"   // U+F002  wi-day-cloudy          – parcialmente nublado
#define WI_DAY_SUNNY_OVERCAST "\xEF\x80\x8C"   // U+F00C  wi-day-sunny-overcast  – nuvens dispersas
#define WI_DAY_RAIN           "\xEF\x80\x88"   // U+F008  wi-day-rain            – chuva
#define WI_DAY_SHOWERS        "\xEF\x80\x89"   // U+F009  wi-day-showers         – aguaceiros
#define WI_DAY_SPRINKLE       "\xEF\x80\x8B"   // U+F00B  wi-day-sprinkle        – chuvisco
#define WI_DAY_SNOW           "\xEF\x80\x8A"   // U+F00A  wi-day-snow            – neve
#define WI_DAY_THUNDERSTORM   "\xEF\x80\x90"   // U+F010  wi-day-thunderstorm    – trovoada
#define WI_DAY_FOG            "\xEF\x80\x83"   // U+F003  wi-day-fog             – nevoeiro / bruma

// ===================== Noite =====================
#define WI_NIGHT_CLEAR        "\xEF\x80\xAE"   // U+F02E  wi-night-clear         – noite limpa
#define WI_NIGHT_CLOUDY       "\xEF\x80\xB1"   // U+F031  wi-night-cloudy        – noite parcialmente nublada
#define WI_NIGHT_RAIN         "\xEF\x80\xB6"   // U+F036  wi-night-rain          – chuva noturna
#define WI_NIGHT_SHOWERS      "\xEF\x80\xB7"   // U+F037  wi-night-showers       – aguaceiros noturnos
#define WI_NIGHT_SNOW         "\xEF\x80\xB8"   // U+F038  wi-night-snow          – neve noturna
#define WI_NIGHT_THUNDERSTORM "\xEF\x80\xBB"   // U+F03B  wi-night-thunderstorm  – trovoada noturna
#define WI_NIGHT_FOG          "\xEF\x81\x8A"   // U+F04A  wi-night-fog           – nevoeiro noturno

// ===================== Neutro =====================
#define WI_CLOUDY             "\xEF\x80\x93"   // U+F013  wi-cloudy              – muito nublado / encoberto

#endif // ICONS_H
