#version 140
#include "colormanagement.glsl"

uniform sampler2D sampler;
in vec2 texcoord0;
out vec4 fragColor;

// linear Rec.2020 to Rec.709, by columns; out of gamut stays negative
const mat3 toRec709 = mat3( 1.6605, -0.1246, -0.0182,
                           -0.5876,  1.1329, -0.1006,
                           -0.0728, -0.0083,  1.1187);

// KWin's doTonemapping (what an HDR player gets), with the video's own peak:
// for this window KWin knows only the peak of SDR.
vec3 tonemap(vec3 color, float peak)
{
    if (peak < maxDestinationLuminance * 1.01)
        return clamp(color, vec3(0.0), vec3(peak));
    vec3 lms = (destinationToLMS * vec4(color, 1.0)).rgb;
    vec3 ICtCp = toICtCp * linearToPq(lms / 10000.0);
    float l = max(singlePqToLinear(ICtCp.r) * 10000.0 / destinationReferenceLuminance, 0.0);
    float inputRange = peak / destinationReferenceLuminance;
    float outputRange = maxDestinationLuminance / destinationReferenceLuminance;
    float v = (outputRange * (1.0 + inputRange) - inputRange) / pow(inputRange, 2.0);
    l = l * (1.0 + l * v) / (1.0 + l);
    ICtCp.r = singleLinearToPq(l * destinationReferenceLuminance / 10000.0);
    color = (lmsToDestination * vec4(pqToLinear(fromICtCp * ICtCp), 1.0)).rgb * 10000.0;
    return clamp(color, vec3(0.0), vec3(maxDestinationLuminance));
}

// The viewer in the page that is open: Resolve underlines its name in red, two
// pixels above the bottom of the window.
// shortcut: the default layout, maximized at 1920x1050; measure again if it changes.
bool isOpen(int x)
{
    vec3 c = texelFetch(sampler, ivec2(x, 1), 0).rgb;
    return c.r > 0.7 && c.g < 0.45 && c.b < 0.45;
}

vec4 viewer()
{
    if (textureSize(sampler, 0) != ivec2(1920, 1050)) return vec4(0.0);
    if (isOpen(909))  return vec4( 461.0,  80.0, 1499.0, 516.0);   // Edit
    if (isOpen(1113)) return vec4( 615.0, 110.0, 1129.0, 399.0);   // Color
    if (isOpen(1317)) return vec4( 451.0, 108.0, 1499.0, 469.0);   // Deliver
    if (isOpen(807))  return vec4( 963.0,  87.0, 1852.0, 485.0);   // Cut
    return vec4(0.0);
}

void main()
{
    vec4 tex = texture(sampler, texcoord0);
    vec2 size = vec2(textureSize(sampler, 0));
    vec2 at = vec2(texcoord0.x, 1.0 - texcoord0.y) * size;
    vec4 area = viewer();
    if (all(greaterThanEqual(at, area.xy)) && all(lessThan(at, area.zw))) {
        // Graphics white (203 nits) is as bright as the desktop's white.
        vec3 nits = toRec709 * pqToLinear(tex.rgb) * 10000.0 * sourceReferenceLuminance / 203.0;
        nits = (colorimetryTransform * vec4(nits, 1.0)).rgb;
        tex = vec4(tonemap(nits, 1000.0 * destinationReferenceLuminance / 203.0), 1.0);
    } else {
        tex = sourceEncodingToNitsInDestinationColorspace(tex);
    }
    fragColor = nitsToDestinationEncoding(tex);
}
