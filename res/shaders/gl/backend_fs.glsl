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
in vec2 vUV;
out vec4 oColor;

// #1863: VR sphere reprojection — window pixel -> perspective ray ->
// yaw/pitch rotation -> sphere direction -> equirect180/360 source UV
// Source format (frame numeric analysis): VR180 distribution standard =
// SBS per-eye 1:1 equirectangular (lon 180 deg x lat 180 deg), not circular fisheye.
vec2 vrProject(vec2 tu) {
    vec2 nd = (tu - 0.5) * 2.0 * vec2(uVrTanHalf, -uVrTanHalf * uVrAspect);
    vec3 ray = normalize(vec3(nd.x, nd.y, 1.0));
    float cy = cos(radians(uVrYaw)), sy = sin(radians(uVrYaw));
    vec3 r1 = vec3(ray.x * cy + ray.z * sy, ray.y, -ray.x * sy + ray.z * cy);
    float cp = cos(radians(uVrPitch)), sp = sin(radians(uVrPitch));
    vec3 dir = vec3(r1.x, r1.y * cp - r1.z * sp, r1.y * sp + r1.z * cp);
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
