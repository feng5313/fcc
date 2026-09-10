#version 430 core
uniform sampler2D uTex;
uniform float uAlpha;
uniform vec2 uShadowPad;
uniform float uShadowOpacity;
// #1863: VR 立体重投影 (与 ps.hlsl uVrMode..uVrAspect 同源语义)
uniform float uVrMode;     // 0=off 1=equirect180(VR180 standard) 2=equirect(360)
uniform float uVrYaw;      // degrees
uniform float uVrPitch;    // degrees
uniform float uVrTanHalf;  // tan(output horizontal fov / 2)
uniform float uVrEyeHalf;  // (reserved: legacy fisheye half-angle, unused now)
uniform float uVrAspect;   // window height / width
uniform float uVrOutProj;  // output projection: 0=rectilinear 1=cylindrical
in vec2 vUV;
out vec4 oColor;

// #1863: VR sphere reprojection — window pixel -> camera-space direction
// (rectilinear / cylindrical) -> yaw/pitch rotation -> sphere direction ->
// equirect180/360 source UV
// Source format (frame numeric analysis): VR180 distribution standard =
// SBS per-eye 1:1 equirectangular (lon 180 deg x lat 180 deg), not circular fisheye.
// Output projection (fix for "severe distortion when rotating the view"):
// rectilinear stretches subjects near window edges (1/cos^2); cylindrical
// maps lon/lat linearly to pixels, so distortion stays constant at any yaw/pitch.
vec2 vrProject(vec2 tu) {
    vec3 dir;
    if (uVrOutProj > 0.5) {
        // cylindrical (equidistant): lon/lat linear in pixel coords
        float lonHalf = atan(uVrTanHalf);               // horizontal half-fov
        float latHalf = atan(uVrTanHalf * uVrAspect);   // vertical half-fov
        float lon = (tu.x - 0.5) * 2.0 * lonHalf;
        float lat = (0.5 - tu.y) * 2.0 * latHalf;       // window v is down
        float cl = cos(lat);
        dir = vec3(sin(lon) * cl, sin(lat), cos(lon) * cl);
    } else {
        // rectilinear: window UV -> camera-space ray (window v is down)
        vec2 nd = (tu - 0.5) * 2.0 * vec2(uVrTanHalf, -uVrTanHalf * uVrAspect);
        dir = normalize(vec3(nd.x, nd.y, 1.0));
    }
    float cy = cos(radians(uVrYaw)), sy = sin(radians(uVrYaw));
    vec3 r1 = vec3(dir.x * cy + dir.z * sy, dir.y, -dir.x * sy + dir.z * cy);
    float cp = cos(radians(uVrPitch)), sp = sin(radians(uVrPitch));
    dir = vec3(r1.x, r1.y * cp - r1.z * sp, r1.y * sp + r1.z * cp);
    float lon = atan(dir.x, dir.z);              // [-PI,PI], forward=0
    float lat = asin(clamp(dir.y, -1.0, 1.0));   // [-PI/2,PI/2], up=+
    if (uVrMode < 1.5) {
        // equirect180: per-eye 1:1 frame = lon 180 x lat 180, center = forward
        if (abs(lon) > 1.5707964) return vec2(-1.0, -1.0);  // behind: no content
        return vec2(0.5 + lon * 0.3183099, 0.5 - lat * 0.3183099);
    }
    return vec2(0.5 + lon * 0.1591549, 0.5 - lat * 0.3183099);
}

void main(){
    vec2 imgMin = uShadowPad;
    vec2 imgMax = vec2(1.0) - uShadowPad;

    bool inside = (vUV.x >= imgMin.x && vUV.x <= imgMax.x &&
                   vUV.y >= imgMin.y && vUV.y <= imgMax.y);

    if(inside){
        vec2 texUV = (vUV - imgMin) / max(imgMax - imgMin, vec2(0.0001));
        vec4 c;
        if (uVrMode > 0.5) {
            vec2 uv = vrProject(texUV);
            if (uv.x < 0.0) { oColor = vec4(0.0, 0.0, 0.0, uAlpha); return; }
            c = texture(uTex, uv);
        } else {
            c = texture(uTex, texUV);
        }
        float a = c.a * uAlpha;
        oColor = vec4(c.rgb * a, a);
    } else {
        float dx=0.0, dy=0.0;
        if(vUV.x < imgMin.x) dx = (imgMin.x - vUV.x) / max(uShadowPad.x, 0.0001);
        else if(vUV.x > imgMax.x) dx = (vUV.x - imgMax.x) / max(uShadowPad.x, 0.0001);
        if(vUV.y < imgMin.y) dy = (imgMin.y - vUV.y) / max(uShadowPad.y, 0.0001);
        else if(vUV.y > imgMax.y) dy = (vUV.y - imgMax.y) / max(uShadowPad.y, 0.0001);
        float dist = sqrt(dx*dx + dy*dy);
        float shadow = uShadowOpacity * exp(-4.0*dist*dist);
        shadow *= 1.0 - smoothstep(0.85, 1.0, dist);
        oColor = vec4(0.0, 0.0, 0.0, shadow * uAlpha);
    }
}
