                 // (#2641)云雾并入烟雾 — sv0-4云组=旧云雾扁盒(横向铺展),
                 // sv5-9烟组=旧烟雾方形bbox(XZ=Y等宽, 非竖直拉高)
                 if(type==11u || (type==12u && cloudSV<5)){
                     // 云组: 扁盒(宽厚比4:1)
                     if(cloudSV==0) ext = float3(1.60, 0.40, 1.60);   // 白云(旧棉花): 宽厚比4:1
                     else           ext = float3(2.00, 0.50, 2.00);   // 乌云/蒸气/雾气/毒气: 扁平铺展
                 } else {
                     // 烟组: 方形bbox X=Y=Z等比例(横向铺展), 宽窄按variant
                     float smkFat = 1.0;
                     if(cloudSV==5)      smkFat = 1.10; // 热汽(旧沸腾水汽): 大团
                     else if(cloudSV==6) smkFat = 1.15; // 酸雾(旧火山酸雾): 宽团
                     else if(cloudSV==7) smkFat = 0.66; // 炊烟: 细瘦
                     else if(cloudSV==8) smkFat = 1.10; // 黑烟(旧浓密黑烟): 粗浓
                     else                smkFat = 0.44; // 燃香(旧蜡烛余烟): 最细
                     ext = float3(smkFat, 1.0, smkFat);
                 }
