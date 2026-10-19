                if(type==12u){
                    // 升腾烟系: 方形bbox(XZ=Y等宽, 非竖直拉高); 宽窄按variant
                    // 3水蒸气(0-2) 3热雾(3-5) 4烟(6-9)
                    float smkFat = 1.0;
                    if(cloudSV==0)      smkFat = 1.10; // 沸腾水汽: 大团
                    else if(cloudSV==1) smkFat = 1.05; // 温泉水汽: 中大团
                    else if(cloudSV==2) smkFat = 0.72; // 蒸汽熨斗: 细束
                    else if(cloudSV==3) smkFat = 1.15; // 桑拿热雾: 宽团
                    else if(cloudSV==4) smkFat = 1.35; // 温泉热雾: 最宽薄展
                    else if(cloudSV==5) smkFat = 1.15; // 火山酸雾: 宽团
                    else if(cloudSV==6) smkFat = 0.66; // 炊烟袅袅: 细瘦
                    else if(cloudSV==7) smkFat = 1.10; // 浓密黑烟: 粗浓
                    else if(cloudSV==8) smkFat = 0.60; // 香炉青烟: 更细
                    else                smkFat = 0.44; // 蜡烛余烟: 最细
                    ext = float3(smkFat, 1.0, smkFat); // 方形bbox: X=Y=Z等比例(雾/烟横向铺展)
                } else {
                    // typeSteam(蒸汽/云雾): 扁盒(横向铺展)
                    if(cloudSV==5) ext = float3(1.60, 0.40, 1.60);   // 棉花白云: 宽厚比4:1
                    else if(cloudSV==4) ext = float3(2.00, 0.50, 2.00); // 水汽白云: 宽厚比4:1
                    else ext = float3(2.00, 0.50, 2.00);              // 蒸汽/雾气: 扁平, 宽厚比4:1
                }