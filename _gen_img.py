import cv2, numpy as np, os
os.makedirs(r'D:\work\icc\test_images', exist_ok=True)
size = 512
img = np.zeros((size, size, 3), dtype=np.uint8)
cell = 32
colors = [(60,76,231),(76,231,60),(231,76,60),(231,231,76)]
for j in range(0, size, cell):
    for i in range(0, size, cell):
        ci = ((i//cell)+(j//cell))%4
        img[j:j+cell, i:i+cell] = colors[ci]
for i in range(0, size, cell):
    cv2.line(img, (i,0), (i,size), (255,255,255), 1)
    cv2.line(img, (0,i), (size,i), (255,255,255), 1)
cv2.circle(img, (256,256), 80, (0,0,0), 3)
cv2.circle(img, (256,256), 40, (255,255,255), -1)
cv2.putText(img, "ICC", (200,265), cv2.FONT_HERSHEY_SIMPLEX, 1.2, (0,0,0), 3)
cv2.putText(img, "SOFTBODY TEST", (120,305), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0,0,0), 2)
cv2.line(img, (0,0), (size,size), (128,128,128), 2)
cv2.line(img, (size,0), (0,size), (128,128,128), 2)
cv2.imwrite(r'D:\work\icc\test_images\grid_test.png', img)
print("Generated grid_test.png")
