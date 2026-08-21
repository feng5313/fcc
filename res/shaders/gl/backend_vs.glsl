#version 430 core
uniform mat4 uMVP;

layout(location=0) in vec3 aPos;
layout(location=1) in vec2 aUV;
out vec2 vUV;

void main(){
    gl_Position = uMVP * vec4(aPos.xy, 0.0, 1.0);
    vUV = aUV;
}
