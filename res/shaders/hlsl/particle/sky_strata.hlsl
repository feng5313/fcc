// 天空显示快照：四层消光权重、风偏和双帧混合与天空合成同步。
Texture2D<float4> mLayerShow : register(t53);
Texture2D<float4> mLayerPrev : register(t54);

float3 meteorRay(float2 uv){
    return skImageUVToRay(uv, mCamera.x, mCamera.y, mCamera.z);
}

bool insideCloudDome(float2 uv){
    return mPrevious.z >= 0.5 && !(mFrame.w > 0.5 && mBounds.x <= mBounds.z &&
        any(uv < mBounds.xy || uv > mBounds.zw));
}

float4 skyStrata(float3 rd){
    float3 midPos = rd * (mWind.z / rd.y);
    float3 wind = float3(mWind.x, 0.0, mWind.y);
    float2 showUv = skOctEncode(midPos - wind * mFrame.x);
    float4 layers = mLayerShow.SampleLevel(s0, showUv, 0);
    if(mCamera.w < 0.999){
        float3 prevWind = float3(mPrevious.x, 0.0, mPrevious.y);
        float2 prevUv = skOctEncode(midPos - prevWind * mFrame.y);
        layers = lerp(mLayerPrev.SampleLevel(s0, prevUv, 0), layers, mCamera.w);
    }
    return layers * smoothstep(0.0, max(0.0002, mWind.w), rd.y);
}
