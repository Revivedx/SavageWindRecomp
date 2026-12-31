// The volumetric fog under one of Video > Colour's looks (volfog.frag.<look>, shaders.c). The fog is mixed in after the scene
// has been through the look, so mixing the look's colours changed far things up to twice as much as without one. Instead: back
// from the pixel to about what the game's own curve would show there, the fog as without a look, and through the look again;
// the pixel moves by the difference, so where there is no fog nothing changes. look_passes.h goes before this, with lk_scene
// giving fog_patch, and fog_grey[12], which volfog.vert.<look> fills with fog_look(vec3(fog_step(i))).
// tests/test_looks.cpp runs it too.
LOOK_GLSL(
// The greys the way back is read from, as the game's curve shows them: closer together in the dark
float fog_step(int i) {
    float t = float(i) / 11.0;
    return t * t * 0.985;
}
vec3 fog_look(vec3 shown) {
    fog_patch = -log(vec3(1.0) - clamp(shown, 0.0, 0.9975));
    return look_picture(vec2(0.0, 0.0), vec3(0.0), false);
}
vec3 fog_unlook(vec3 c) {
    vec3 shown = vec3(0.0);
    for (int i = 0; i < 11; i++)
        shown = shown + clamp((c - fog_grey[i]) / max(fog_grey[i + 1] - fog_grey[i], vec3(0.0001)), 0.0, 1.0) * (fog_step(i + 1) - fog_step(i));
    return shown;
}
vec3 fog_relook(vec3 fogged, vec3 clear, vec3 c) {
    return clamp(c + (fog_look(fogged) - fog_look(clear)), 0.0, 1.0);
}
)
