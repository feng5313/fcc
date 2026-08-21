#version 430 core
uniform sampler2D uTex;
uniform float uAlpha;
uniform vec2 uShadowPad;
uniform float uShadowOpacity;
in vec2 vUV;
out vec4 oColor;

void main(){
    vec2 imgMin = uShadowPad;
    vec2 imgMax = vec2(1.0) - uShadowPad;

    bool inside = (vUV.x >= imgMin.x && vUV.x <= imgMax.x &&
                   vUV.y >= imgMin.y && vUV.y <= imgMax.y);

    if(inside){
        vec2 texUV = (vUV - imgMin) / max(imgMax - imgMin, vec2(0.0001));
        vec4 c = texture(uTex, texUV);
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
