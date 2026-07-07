import cv2, numpy as np
orig = cv2.imread(r'D:\work\icc\test_images\grid_test.png')
rendered = cv2.imread(r'D:\work\icc\build\icc_softbody_rendered.png')
if orig.shape[:2] != rendered.shape[:2]:
    rendered = cv2.resize(rendered, (orig.shape[1], orig.shape[0]))
og = cv2.cvtColor(orig, cv2.COLOR_BGR2GRAY).astype(np.float32)
rg = cv2.cvtColor(rendered, cv2.COLOR_BGR2GRAY).astype(np.float32)
print('brightness orig:', round(og.mean(),1), 'rend:', round(rg.mean(),1))
h,w = og.shape
cx1,cx2,cy1,cy2 = int(w*0.3),int(w*0.7),int(h*0.3),int(h*0.7)
oro, rro = og[cy1:cy2,cx1:cx2], rg[cy1:cy2,cx1:cx2]
print('=== horizontal shifts (geometric deformation) ===')
for rf in [0.2,0.35,0.5,0.65,0.8]:
    r = int(oro.shape[0]*rf)
    ol, rl = oro[r,:], rro[r,:]
    c = np.correlate(ol-ol.mean(), rl-rl.mean(), mode='same')
    pk = np.argmax(c); ct = len(ol)//2
    print(f'  row {rf:.2f}: shift={pk-ct}px')
print('=== vertical shifts ===')
for cf in [0.2,0.5,0.8]:
    c_idx = int(oro.shape[1]*cf)
    ol, rl = oro[:,c_idx], rro[:,c_idx]
    c = np.correlate(ol-ol.mean(), rl-rl.mean(), mode='same')
    pk = np.argmax(c); ct = len(ol)//2
    print(f'  col {cf:.2f}: shift={pk-ct}px')
# Check color channel changes (brightness only, no geometry)
print('=== color analysis ===')
for ch, name in [(0,'B'),(1,'G'),(2,'R')]:
    oc = orig[:,:,ch].astype(np.float32)[cy1:cy2,cx1:cx2]
    rc = rendered[:,:,ch].astype(np.float32)[cy1:cy2,cx1:cx2]
    diff = np.abs(oc - rc)
    print(f'  {name}: orig_mean={oc.mean():.0f} rend_mean={rc.mean():.0f} diff_mean={diff.mean():.1f}')
