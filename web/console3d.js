// SPDX-License-Identifier: GPL-2.0-or-later
// The console in the intro: a real 3D model (web/models/gamecube, GPL-3.0-or-later, by Hakimba/cartouche)
// drawn with three.js. It uses the model's own animations for the lid and the disc.
import * as THREE from 'three';
import { GLTFLoader } from './vendor/three/GLTFLoader.js';
import { OrbitControls } from './vendor/three/OrbitControls.js';
import { RoomEnvironment } from './vendor/three/RoomEnvironment.js';

export async function createConsole(host, { onPower, onConsole, tag }) {
  const renderer = new THREE.WebGLRenderer({ antialias: true, alpha: true });
  renderer.setPixelRatio(Math.min(devicePixelRatio, 2));
  renderer.toneMapping = THREE.ACESFilmicToneMapping;
  renderer.toneMappingExposure = 1.05;
  renderer.shadowMap.enabled = true;
  renderer.shadowMap.type = THREE.PCFSoftShadowMap;
  host.appendChild(renderer.domElement);

  const scene = new THREE.Scene();
  scene.environment = new THREE.PMREMGenerator(renderer).fromScene(new RoomEnvironment(), 0.04).texture;
  const camera = new THREE.PerspectiveCamera(30, 1, 0.01, 50);
  const key = new THREE.DirectionalLight(0xffffff, 1.6);
  key.position.set(1.2, 2.4, 1.6); key.castShadow = true; key.shadow.mapSize.set(1024, 1024);
  Object.assign(key.shadow.camera, { left: -0.5, right: 0.5, top: 0.5, bottom: -0.5, near: 0.1, far: 6 });
  scene.add(key, new THREE.HemisphereLight(0xbfb6ff, 0x1a1640, 0.6));
  const rim = new THREE.DirectionalLight(0x9d8cff, 1.2); rim.position.set(-1.5, 1, -2); scene.add(rim);

  const gltf = await new GLTFLoader().loadAsync('web/models/gamecube/gamecube.glb');
  const model = gltf.scene;
  model.traverse((o) => { if (o.isMesh) { o.castShadow = true; o.receiveShadow = true; } });
  scene.add(model);
  const byName = (n) => model.getObjectByName(n);
  const disc = byName('MiniDisc'), power = byName('Power'), light = byName('Light');
  const consoleBody = byName('GameCube');

  // frame the console (not the disc lying beside it)
  const box = new THREE.Box3().setFromObject(consoleBody);
  const size = box.getSize(new THREE.Vector3()), center = box.getCenter(new THREE.Vector3());
  const ground = new THREE.Mesh(new THREE.PlaneGeometry(4, 4), new THREE.ShadowMaterial({ opacity: 0.35 }));
  ground.rotation.x = -Math.PI / 2; ground.position.y = box.min.y; ground.receiveShadow = true; scene.add(ground);
  const radius = size.length() / 2;
  const controls = new OrbitControls(camera, renderer.domElement);
  controls.target.copy(center);
  camera.position.copy(center).add(new THREE.Vector3(1.1, 0.75, 1.5).normalize().multiplyScalar(radius * 3.6));
  controls.enablePan = false; controls.enableDamping = true;
  controls.minDistance = radius * 2.2; controls.maxDistance = radius * 6;
  controls.maxPolarAngle = Math.PI * 0.49;
  controls.autoRotate = true; controls.autoRotateSpeed = 0.6;
  controls.addEventListener('start', () => { controls.autoRotate = false; });

  // materials we light up: power button pulse when a disc is in, green lamp when on
  const powerMat = power.material = power.material.clone();
  const lampMat = light.material = light.material.clone();
  const labelMesh = disc.getObjectByName('Disc label');
  const labelMat = labelMesh ? (labelMesh.material = labelMesh.material.clone()) : null;
  disc.visible = false;
  // the lid's round dimple is dark grey in the model, which reads as a disc already inside: make it indigo
  model.traverse((o) => { if (o.isMesh && o.material?.name === 'dimple') { o.material = o.material.clone(); o.material.color.set(0x3d3296); } });

  // a soft halo over the power button, pulsing while it waits to be pressed (hidden when the console is in the way)
  const powerCenter = new THREE.Box3().setFromObject(power).getCenter(new THREE.Vector3());
  const glowTex = (() => {
    const c = document.createElement('canvas'); c.width = c.height = 128;
    const g = c.getContext('2d'), r = g.createRadialGradient(64, 64, 0, 64, 64, 64);
    r.addColorStop(0, 'rgba(255,255,255,1)'); r.addColorStop(0.25, 'rgba(190,170,255,.9)'); r.addColorStop(1, 'rgba(120,90,255,0)');
    g.fillStyle = r; g.fillRect(0, 0, 128, 128); return new THREE.CanvasTexture(c);
  })();
  const halo = new THREE.Sprite(new THREE.SpriteMaterial({ map: glowTex, color: 0xb9a8ff, blending: THREE.AdditiveBlending, depthWrite: false, transparent: true }));
  halo.position.copy(powerCenter).y += size.y * 0.02; halo.visible = false; scene.add(halo);

  const mixer = new THREE.AnimationMixer(model);
  const clip = (n) => { const a = mixer.clipAction(THREE.AnimationClip.findByName(gltf.animations, n)); a.setLoop(THREE.LoopOnce); a.clampWhenFinished = true; return a; };
  const play = (n) => new Promise((res) => {
    mixer.stopAllAction();
    const a = clip(n); a.reset().play();
    const done = (e) => { if (e.action === a) { mixer.removeEventListener('finished', done); res(); } };
    mixer.addEventListener('finished', done);
  });

  // our own disc movement (the model's clip slides it in from the floor): straight down from above, spinning
  const seat = new THREE.Vector3(0, 1.02, 0.075), above = new THREE.Vector3(0, 3.2, 0.075);
  let tween = null;
  const lower = (goingIn) => new Promise((res) => {
    disc.visible = true;
    tween = { t0: performance.now(), ms: goingIn ? 1300 : 900, goingIn, res };
  });
  function stepTween() {
    if (!tween) return;
    const k = Math.min(1, (performance.now() - tween.t0) / tween.ms);
    const e = tween.goingIn ? 1 - Math.pow(1 - k, 3) : k * k;          // ease out when settling, ease in when lifting
    const p = tween.goingIn ? e : 1 - e;                               // 1 = seated
    disc.position.lerpVectors(above, seat, p);
    disc.rotation.y = (1 - p) * Math.PI * 3;                           // spins down to a stop
    disc.scale.setScalar(0.6 + 0.4 * Math.min(1, p * 1.6));
    if (k >= 1) { const r = tween.res; if (!tween.goingIn) disc.visible = false; tween = null; r(); }
  }

  let pulse = false, on = false;
  const resize = () => {
    const w = host.clientWidth, h = host.clientHeight;
    renderer.setSize(w, h, false); camera.aspect = w / h;
    // keep the console's width in view on tall (phone) screens: fix the horizontal angle, not the vertical
    camera.fov = Math.max(30, 2 * Math.atan(Math.tan(THREE.MathUtils.degToRad(19)) / camera.aspect) * 180 / Math.PI);
    camera.updateProjectionMatrix();
  };
  new ResizeObserver(resize).observe(host); resize();

  // click the power button on the model
  // the button really moves: it sinks while held and springs back on release
  const powerRestY = power.position.y, pressDepth = 0.035;   // model units; the button stands 0.04 proud
  let held = false, pressAmt = 0;
  const ray = new THREE.Raycaster(), ptr = new THREE.Vector2();
  let down = null;
  const hit = (e) => {
    const r = renderer.domElement.getBoundingClientRect();
    ptr.set(((e.clientX - r.left) / r.width) * 2 - 1, -((e.clientY - r.top) / r.height) * 2 + 1);
    ray.setFromCamera(ptr, camera);
    return ray.intersectObject(power, true).length > 0;
  };
  renderer.domElement.addEventListener('pointerdown', (e) => {
    down = [e.clientX, e.clientY];
    if (hit(e)) { held = true; controls.enabled = false; }   // pressing the button, not turning the console
  });
  // a press that starts on the button counts when it is released anywhere near it (fingers wander a
  // little on phones); it never turns the console because the controls are off while it is held
  let pressed = false;
  addEventListener('pointerup', (e) => {
    if (!held) return;
    held = false; controls.enabled = true;
    pressed = true; setTimeout(() => { pressed = false; }, 400);   // the click that follows is this press
    if (down && Math.hypot(e.clientX - down[0], e.clientY - down[1]) < 40) onPower(e);
  });
  renderer.domElement.addEventListener('pointermove', (e) => { renderer.domElement.style.cursor = hit(e) ? 'pointer' : ''; });
  renderer.domElement.addEventListener('click', (e) => {
    if (pressed) return;   // already handled as a power press
    if (down && Math.hypot(e.clientX - down[0], e.clientY - down[1]) > 8) return;  // that was a drag
    hit(e);
    if (ray.intersectObject(model, true).length) onConsole?.();   // the lid, tray or body: explain what to do
  });

  const clock = new THREE.Clock();
  let zoom = null, camMove = null, running = true;
  renderer.setAnimationLoop(() => {
    if (!running) return;
    const dt = clock.getDelta(), t = clock.elapsedTime;
    mixer.update(dt); stepTween();
    pressAmt += ((held ? 1 : 0) - pressAmt) * Math.min(1, dt * (held ? 30 : 14));
    power.position.y = powerRestY - pressDepth * pressAmt;
    const waiting = pulse && !on, s = 0.5 + 0.5 * Math.sin(t * 4.5);
    if (waiting) { powerMat.emissive.setRGB(0.5, 0.35, 1); powerMat.emissiveIntensity = 0.6 + 1.4 * s; }
    else if (!on) powerMat.emissive.setRGB(0, 0, 0);
    halo.visible = waiting;
    halo.scale.setScalar(size.x * (0.22 + 0.1 * s)); halo.material.opacity = 0.55 + 0.45 * s;
    if (tag) {   // a label pinned to the power button while it waits to be pressed
      const v = powerCenter.clone().project(camera);
      tag.style.transform = `translate(${(v.x + 1) / 2 * host.clientWidth}px, ${(1 - v.y) / 2 * host.clientHeight}px)`;
      tag.classList.toggle('show', waiting && !zoom && !camMove);
    }
    if (camMove) {   // swing round so the power button faces the visitor
      const k = Math.min(1, (performance.now() - camMove.t0) / camMove.ms), e = k * k * (3 - 2 * k);
      camera.position.copy(center).add(camMove.from.clone().lerp(camMove.to, e).normalize().multiplyScalar(camMove.dist));
      camera.lookAt(center);
      if (k >= 1) camMove = null;
    } else if (zoom) {   // glide in towards the console as the scene fades
      const k = Math.min(1, (performance.now() - zoom.t0) / zoom.ms), e = k * k * (3 - 2 * k);
      camera.position.lerpVectors(zoom.from, zoom.to, e);
      camera.lookAt(center);
    } else controls.update();
    renderer.render(scene, camera);
  });

  return {
    // the lid opens, the disc is lowered in from above while it turns, settles on the spindle, the lid shuts
    // quick: for returning visitors, the disc is simply in (no lid or disc animation) and the console
    // turns to the power button straight away
    async insert(name, hue, quick) {
      on = false; pulse = false; lampMat.emissive.setRGB(0, 0, 0);
      mixer.stopAllAction();
      if (labelMat && quick) labelMat.color.setHSL(hue / 360, 0.55, 0.62);
      if (quick) { disc.visible = true; disc.position.copy(seat); disc.rotation.y = 0; disc.scale.setScalar(1); }
      else {
        await play('Open lid');
        if (disc.visible) await lower(false);      // lift the old disc out first
        if (labelMat) labelMat.color.setHSL(hue / 360, 0.55, 0.62);
        await lower(true);
        await play('Close lid');
      }
      // turn to a view where the power button (back-left of the top) is easy to see, then let it glow
      controls.autoRotate = false;
      const ms = quick ? 500 : 1100;
      camMove = { t0: performance.now(), ms, dist: camera.position.distanceTo(center),
        from: camera.position.clone().sub(center).normalize(), to: new THREE.Vector3(-1.0, 1.25, 1.1).normalize() };
      await new Promise((r) => setTimeout(r, ms));
      pulse = true;
    },
    powerOn() {
      on = true;
      lampMat.emissive.setRGB(0.2, 1, 0.45); lampMat.emissiveIntensity = 2.5;
      powerMat.emissive.setRGB(0.15, 0.6, 0.3);
    },
    zoomIn(ms) {
      controls.autoRotate = false;
      const dir = camera.position.clone().sub(center).normalize();
      zoom = { t0: performance.now(), ms, from: camera.position.clone(), to: center.clone().add(dir.multiplyScalar(radius * 1.1)) };
    },
    stop() { running = false; renderer.setAnimationLoop(null); renderer.dispose(); renderer.forceContextLoss(); renderer.domElement.remove(); },
  };
}
