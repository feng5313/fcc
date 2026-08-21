#version 430 core
void main(){
  // 覆盖裁剪空间的全屏大三角
  vec2 v = vec2((gl_VertexID == 2) ? 3.0 : -1.0, (gl_VertexID == 1) ? 3.0 : -1.0);
  gl_Position = vec4(v, 0.0, 1.0);
}
