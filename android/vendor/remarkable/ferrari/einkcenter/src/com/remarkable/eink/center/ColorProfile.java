// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
package com.remarkable.eink.center;

import org.json.JSONObject;

/** Integer, locale-independent mirror of the host colour-adjustment wire
 * format. Mutable copies make SeekBar updates cheap; stores always serialize a
 * snapshot, so callers cannot mutate persisted state accidentally. */
final class ColorProfile {
    int brightness = 0;
    int contrast = 100;
    int gamma = 100;
    int saturation = 100;
    int hue = 0;
    int temperature = 0;
    int tint = 0;
    int red = 100;
    int green = 100;
    int blue = 100;

    ColorProfile() {}

    ColorProfile(ColorProfile other) {
        brightness = other.brightness;
        contrast = other.contrast;
        gamma = other.gamma;
        saturation = other.saturation;
        hue = other.hue;
        temperature = other.temperature;
        tint = other.tint;
        red = other.red;
        green = other.green;
        blue = other.blue;
    }

    ColorProfile copy() { return new ColorProfile(this); }

    /** Non-destructive profile overlay used by per-app monochrome flattening.
     * Saturation zero produces equal RGB channels in the host's YIQ transform
     * while preserving the user's brightness, contrast, gamma, and gains. */
    ColorProfile flattenedCopy() {
        final ColorProfile value = copy();
        value.saturation = 0;
        return value;
    }

    ColorProfile sanitize() {
        brightness = clamp(brightness, -50, 50);
        contrast = clamp(contrast, 50, 150);
        gamma = clamp(gamma, 50, 200);
        saturation = clamp(saturation, 0, 200);
        hue = clamp(hue, -180, 180);
        temperature = clamp(temperature, -100, 100);
        tint = clamp(tint, -100, 100);
        red = clamp(red, 50, 150);
        green = clamp(green, 50, 150);
        blue = clamp(blue, 50, 150);
        return this;
    }

    boolean isNeutral() {
        return brightness == 0 && contrast == 100 && gamma == 100
                && saturation == 100 && hue == 0 && temperature == 0
                && tint == 0 && red == 100 && green == 100 && blue == 100;
    }

    int get(String key) {
        switch (key) {
            case "brightness": return brightness;
            case "contrast": return contrast;
            case "gamma": return gamma;
            case "saturation": return saturation;
            case "hue": return hue;
            case "temperature": return temperature;
            case "tint": return tint;
            case "red": return red;
            case "green": return green;
            case "blue": return blue;
            default: return 0;
        }
    }

    void set(String key, int value) {
        switch (key) {
            case "brightness": brightness = value; break;
            case "contrast": contrast = value; break;
            case "gamma": gamma = value; break;
            case "saturation": saturation = value; break;
            case "hue": hue = value; break;
            case "temperature": temperature = value; break;
            case "tint": tint = value; break;
            case "red": red = value; break;
            case "green": green = value; break;
            case "blue": blue = value; break;
            default: break;
        }
        sanitize();
    }

    JSONObject toJson() {
        final JSONObject value = new JSONObject();
        try {
            value.put("brightness", brightness);
            value.put("contrast", contrast);
            value.put("gamma", gamma);
            value.put("saturation", saturation);
            value.put("hue", hue);
            value.put("temperature", temperature);
            value.put("tint", tint);
            value.put("red", red);
            value.put("green", green);
            value.put("blue", blue);
        } catch (Exception impossible) {
            // JSONObject accepts all integer values above.
        }
        return value;
    }

    String encode() { return toJson().toString(); }

    static ColorProfile decode(String encoded) {
        final ColorProfile profile = new ColorProfile();
        if (encoded == null || encoded.isEmpty()) return profile;
        try {
            final JSONObject value = new JSONObject(encoded);
            profile.brightness = value.optInt("brightness", profile.brightness);
            profile.contrast = value.optInt("contrast", profile.contrast);
            profile.gamma = value.optInt("gamma", profile.gamma);
            profile.saturation = value.optInt("saturation", profile.saturation);
            profile.hue = value.optInt("hue", profile.hue);
            profile.temperature = value.optInt("temperature", profile.temperature);
            profile.tint = value.optInt("tint", profile.tint);
            profile.red = value.optInt("red", profile.red);
            profile.green = value.optInt("green", profile.green);
            profile.blue = value.optInt("blue", profile.blue);
        } catch (Exception ignored) {
            // A corrupt preference safely becomes the neutral profile.
            return new ColorProfile();
        }
        return profile.sanitize();
    }

    @Override public boolean equals(Object other) {
        if (!(other instanceof ColorProfile)) return false;
        final ColorProfile value = (ColorProfile) other;
        return brightness == value.brightness && contrast == value.contrast
                && gamma == value.gamma && saturation == value.saturation
                && hue == value.hue && temperature == value.temperature
                && tint == value.tint && red == value.red && green == value.green
                && blue == value.blue;
    }

    @Override public int hashCode() { return encode().hashCode(); }

    private static int clamp(int value, int minimum, int maximum) {
        return Math.max(minimum, Math.min(maximum, value));
    }
}
