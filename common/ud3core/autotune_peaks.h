/*
 * UD3
 *
 * Copyright (c) 2018 Jens Kerrinnes
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

/**
 * @file autotune_peaks.h
 * @brief Peaks of a tune sweep curve ("tune sweep", feature tune_data=1)
 *
 * Only included by autotune.c (and by test programs on a PC): plain C, no hardware or RTOS.
 *
 * The rule:
 * 1. The curve is smoothed with 1-2-1 weights (the ends repeat their sample). Detection runs on the smoothed curve,
 *    the reported index and current are the raw maximum within one point of the smoothed peak.
 * 2. Noise: sigma from the median of the absolute second differences of the raw curve (robust: a peak only changes a
 *    few of them). The noise floor is the larger of the floor given by the caller (a few ADC counts) and 3 sigma.
 *    If the smoothed curve stays below the noise floor, nothing was measured: no peaks, *no_current = 1.
 * 3. Candidates are local maxima of the smoothed curve; a flat top is one candidate (its middle). The first and last
 *    point can be candidates (a peak at the edge of the range: the caller sees index 0 or points-1).
 * 4. Prominence: from the candidate, each side is followed until a higher point, and the lowest point on the way is
 *    that side's base (of two equally high points the left one counts as higher, so exactly one point is the
 *    highest). A side that runs to the end of the curve without a higher point does not count
 *    (otherwise a peak close to the edge would lose its prominence to the few points between it and the edge); if
 *    neither side meets a higher point (the highest peak), the base is the lowest of both sides.
 *    Base = the higher of the counted sides.
 * 5. A candidate is a peak if its prominence is at least TUNE_PEAK_PROMINENCE_PCT % of the curve's span
 *    (highest - lowest smoothed value), at least TUNE_PEAK_NOISE_SIGMAS times the noise of the smoothed curve and at
 *    least the noise floor, and it stands at least TUNE_PEAK_HEIGHT_PCT % of the span above the lowest value.
 * 6. At most TUNE_PEAKS_MAX peaks (the most prominent), sorted by index, which is sorted by frequency.
 * 7. Position: the middle of the peak's top, the points next to it within TUNE_TOP_PCT % of its prominence or
 *    TUNE_TOP_NOISE_SIGMAS noise sigmas of its height (at most half the prominence), so a broad or flat top (noise,
 *    the 0.1 A steps at low currents) is reported at its middle. A top that reaches the first or last point stays at
 *    the local maximum. (Since sweep version 2 no point reaches the current limit, so the limit no longer cuts tops
 *    flat.) Reported:
 *    the raw maximum within one point of that position.
 */
#ifndef AUTOTUNE_PEAKS_H
#define AUTOTUNE_PEAKS_H

#include <stdint.h>

#define TUNE_PEAKS_MAX 8
/** Prominence needed, in % of the curve's span */
#define TUNE_PEAK_PROMINENCE_PCT 15
/** Height above the lowest value needed, in % of the curve's span */
#define TUNE_PEAK_HEIGHT_PCT 25
/** Prominence needed, in noise sigmas of the smoothed curve */
#define TUNE_PEAK_NOISE_SIGMAS 8
/** The noise floor in noise sigmas of the raw curve */
#define TUNE_FLOOR_NOISE_SIGMAS 3
/** Width of a peak's top: points within this % of the prominence below the top (see step 7) */
#define TUNE_TOP_PCT 5
/** ... or within this many noise sigmas of the smoothed curve, whichever is more */
#define TUNE_TOP_NOISE_SIGMAS 3

typedef struct {
    uint16_t index;      /**< point index (raw maximum next to the smoothed peak) */
    uint16_t current;    /**< raw current at that point (units of the curve, 0.1 A) */
    uint32_t prominence; /**< prominence on the smoothed curve (4x the curve's units) */
} tune_peak_t;

/** Median of v[0..n-1] (sorts v) */
static uint32_t tune_peaks_median(uint32_t * v, uint16_t n){
    if(n == 0) return 0;
    for(uint16_t i = 1; i < n; i++){
        uint32_t x = v[i];
        uint16_t j = i;
        while(j > 0 && v[j-1] > x){
            v[j] = v[j-1];
            j--;
        }
        v[j] = x;
    }
    return v[n/2];
}

/**
 * @brief Finds the peaks of a sweep curve
 * @param curr the measured currents, n points
 * @param n number of points (at most 65535)
 * @param floor noise floor of the measurement in the curve's units (at least 1 is used)
 * @param work 2*n words of scratch memory
 * @param peaks TUNE_PEAKS_MAX entries for the result, sorted by index
 * @param no_current set to 1 if the whole curve is below the noise floor (no peaks then), else 0
 * @return number of peaks
 */
static uint8_t tune_find_peaks(const uint16_t * curr, uint16_t n, uint16_t floor, uint32_t * work,
                               tune_peak_t * peaks, uint8_t * no_current){
    *no_current = 0;
    if(n == 0){
        *no_current = 1;
        return 0;
    }
    uint32_t * s = work;
    uint32_t * tmp = work + n;

    //1-2-1 smoothing, 4x scale
    for(uint16_t i = 0; i < n; i++){
        uint32_t l = curr[i > 0 ? i-1 : i];
        uint32_t r = curr[i+1 < n ? i+1 : i];
        s[i] = l + 2UL * curr[i] + r;
    }

    //noise of the raw curve: white noise sigma gives second differences of sigma*sqrt(6), median |N(0,1)| = 0.6745
    uint16_t nd = 0;
    for(uint16_t i = 1; i+1 < n; i++){
        int32_t d = (int32_t)curr[i-1] - 2L * curr[i] + (int32_t)curr[i+1];
        tmp[nd++] = d < 0 ? (uint32_t)-d : (uint32_t)d;
    }
    float sigma = (float)tune_peaks_median(tmp, nd) / (0.6745f * 2.449f);

    uint32_t smax = 0, smin = UINT32_MAX;
    for(uint16_t i = 0; i < n; i++){
        if(s[i] > smax) smax = s[i];
        if(s[i] < smin) smin = s[i];
    }

    float floor4 = 4.0f * (float)(floor ? floor : 1);
    if(floor4 < 4.0f * TUNE_FLOOR_NOISE_SIGMAS * sigma) floor4 = 4.0f * TUNE_FLOOR_NOISE_SIGMAS * sigma;
    if((float)smax < floor4){
        *no_current = 1;
        return 0;
    }

    uint32_t span = smax - smin;
    //needed prominence, 4x scale: the smoothed curve has a noise of sigma*sqrt(6) (in 4x units)
    float need = (float)span * TUNE_PEAK_PROMINENCE_PCT / 100.0f;
    if(need < TUNE_PEAK_NOISE_SIGMAS * 2.449f * sigma) need = TUNE_PEAK_NOISE_SIGMAS * 2.449f * sigma;
    if(need < floor4) need = floor4;
    float need_height = (float)span * TUNE_PEAK_HEIGHT_PCT / 100.0f;

    uint8_t count = 0;
    uint16_t i = 0;
    while(i < n){
        //a candidate: higher than the point before (or the first point), then a flat top i..j, then lower (or the end)
        if(i > 0 && s[i] <= s[i-1]){
            i++;
            continue;
        }
        uint16_t j = i;
        while(j+1 < n && s[j+1] == s[i]) j++;
        if(j+1 < n && s[j+1] > s[i]){
            i = j+1;
            continue;
        }
        uint32_t h = s[i];

        //left side
        uint8_t left_has = 0, left_closed = 0;
        uint32_t left_min = UINT32_MAX;
        for(int32_t k = (int32_t)i-1; k >= 0; k--){
            if(s[k] >= h){
                left_closed = 1;
                break;
            }
            left_has = 1;
            if(s[k] < left_min) left_min = s[k];
        }
        //right side
        uint8_t right_has = 0, right_closed = 0;
        uint32_t right_min = UINT32_MAX;
        for(uint32_t k = (uint32_t)j+1; k < n; k++){
            if(s[k] > h){
                right_closed = 1;
                break;
            }
            right_has = 1;
            if(s[k] < right_min) right_min = s[k];
        }

        uint32_t base;
        if(left_closed && right_closed){
            base = left_min > right_min ? left_min : right_min;
        }else if(left_closed){
            base = left_min;
        }else if(right_closed){
            base = right_min;
        }else{
            //the highest point: the lowest of both sides
            base = left_min < right_min ? left_min : right_min;
            if(!left_has && !right_has) base = h;
        }
        //a closed side without points in between cannot happen (the neighbour of a candidate is lower)
        uint32_t prom = h > base ? h - base : 0;

        if((float)prom >= need && (float)(h - smin) >= need_height && prom > 0){
            //the top: the points around the candidate within TUNE_TOP_PCT % of the prominence (at least
            //TUNE_TOP_NOISE_SIGMAS noise sigmas) of its height. A wide top (a broad peak, noise or equal readings on
            //it) is reported at its middle, not where the noise happened to be highest. A top that reaches the first
            //or last point keeps the candidate (a peak at the edge stays at the edge).
            float tol = (float)prom * TUNE_TOP_PCT / 100.0f;
            if(tol < TUNE_TOP_NOISE_SIGMAS * 2.449f * sigma) tol = TUNE_TOP_NOISE_SIGMAS * 2.449f * sigma;
            if(tol > (float)prom / 2) tol = (float)prom / 2;
            uint16_t a = i, b = j;
            while(a > 0 && (float)s[a-1] >= (float)h - tol) a--;
            while(b+1 < n && (float)s[b+1] >= (float)h - tol) b++;
            uint16_t m = (uint16_t)(((uint32_t)i + j) / 2);
            if(a > 0 && b+1 < n) m = (uint16_t)(((uint32_t)a + b) / 2);
            //raw maximum within one point of the middle of the top
            uint16_t best = m;
            if(m > 0 && curr[m-1] > curr[best]) best = m-1;
            if(m+1 < n && curr[m+1] > curr[best]) best = m+1;
            tune_peak_t p = {best, curr[best], prom};
            if(count < TUNE_PEAKS_MAX){
                peaks[count++] = p;
            }else{
                //full: replace the least prominent one if this one is more prominent
                uint8_t least = 0;
                for(uint8_t q = 1; q < count; q++){
                    if(peaks[q].prominence < peaks[least].prominence) least = q;
                }
                if(p.prominence > peaks[least].prominence) peaks[least] = p;
            }
        }
        i = j+1;
    }

    //sort by index, drop a duplicate index (two tops that picked the same raw point)
    for(uint8_t a = 1; a < count; a++){
        tune_peak_t x = peaks[a];
        uint8_t b = a;
        while(b > 0 && peaks[b-1].index > x.index){
            peaks[b] = peaks[b-1];
            b--;
        }
        peaks[b] = x;
    }
    uint8_t out = 0;
    for(uint8_t a = 0; a < count; a++){
        if(out > 0 && peaks[out-1].index == peaks[a].index){
            if(peaks[a].prominence > peaks[out-1].prominence) peaks[out-1] = peaks[a];
            continue;
        }
        peaks[out++] = peaks[a];
    }
    return out;
}

#endif
