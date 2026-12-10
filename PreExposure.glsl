// The frame images (radiance, bloom) are half floats: largest value 65504, relative precision 2^-11.
// Radiance is stored multiplied by a constant, i.e. in units 8 times larger, so that the brightest source,
// the sun (~84000), and the sum of the bloom levels around it (a few times more) fit, while values down to ~1e-3
// keep the full relative precision. The tonemapping divides it back out.
const float preExposure = 1.0 / 8.0;

// Larger values would round to infinity, and bloom would spread it over the screen
const float maxHalfFloat = 65504.0;

vec3 storedRadiance(vec3 radiance) {
    return min(radiance * preExposure, vec3(maxHalfFloat));
}
