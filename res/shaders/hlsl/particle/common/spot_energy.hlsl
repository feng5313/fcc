// unitPos 为以光心为原点、以光照半径为单位的平面坐标。
float spotWeight(float2 unitPos){
    return pow(saturate(1.0 - length(unitPos)), 1.3);
}
