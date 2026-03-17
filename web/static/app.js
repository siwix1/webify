// Webify - Browser-based remote desktop client

const MSG_BITMAP = 0x01;
const MSG_READY  = 0x02;
const MSG_ERROR  = 0x03;

let ws = null;
let canvas = null;
let ctx = null;
let sessionWidth = 0;
let sessionHeight = 0;

function setStatus(msg) {
    document.getElementById('status').textContent = msg;
}

function connect() {
    const host = document.getElementById('host').value.trim();
    const port = parseInt(document.getElementById('port').value) || 3389;
    const user = document.getElementById('user').value.trim();
    const pass = document.getElementById('pass').value;
    const program = document.getElementById('program').value.trim();

    if (!host || !user) {
        setStatus('Please fill in hostname and username');
        return;
    }

    const btn = document.getElementById('connectBtn');
    btn.disabled = true;
    setStatus('Connecting...');

    const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
    ws = new WebSocket(`${proto}//${location.host}/ws`);
    ws.binaryType = 'arraybuffer';

    ws.onopen = () => {
        // Send connect request
        ws.send(JSON.stringify({
            hostname: host,
            port: port,
            username: user,
            password: pass,
            width: window.innerWidth,
            height: window.innerHeight,
            program: program
        }));
        setStatus('Authenticating...');
    };

    ws.onmessage = (event) => {
        if (!(event.data instanceof ArrayBuffer)) return;
        const data = new DataView(event.data);
        const msgType = data.getUint8(0);

        switch (msgType) {
            case MSG_READY:
                handleReady(data);
                break;
            case MSG_BITMAP:
                handleBitmap(data, event.data);
                break;
            case MSG_ERROR:
                const errMsg = new TextDecoder().decode(new Uint8Array(event.data, 1));
                setStatus('Error: ' + errMsg);
                btn.disabled = false;
                break;
        }
    };

    ws.onclose = () => {
        setStatus('Disconnected');
        btn.disabled = false;
        document.getElementById('login').style.display = 'block';
        document.getElementById('desktop').style.display = 'none';
    };

    ws.onerror = () => {
        setStatus('Connection failed');
        btn.disabled = false;
    };
}

function handleReady(data) {
    sessionWidth = data.getUint32(1, true);
    sessionHeight = data.getUint32(5, true);

    // Switch to desktop view
    document.getElementById('login').style.display = 'none';
    document.getElementById('desktop').style.display = 'block';

    canvas = document.getElementById('canvas');
    canvas.width = sessionWidth;
    canvas.height = sessionHeight;
    ctx = canvas.getContext('2d');

    // Scale canvas to fit window
    scaleCanvas();
    window.addEventListener('resize', scaleCanvas);

    // Set up input handlers
    setupInput();
}

function scaleCanvas() {
    if (!canvas) return;
    const scaleX = window.innerWidth / sessionWidth;
    const scaleY = window.innerHeight / sessionHeight;
    const scale = Math.min(scaleX, scaleY);

    canvas.style.width = (sessionWidth * scale) + 'px';
    canvas.style.height = (sessionHeight * scale) + 'px';
    canvas.style.margin = 'auto';
}

function handleBitmap(data, buffer) {
    if (!ctx) return;

    const x = data.getUint32(1, true);
    const y = data.getUint32(5, true);
    const w = data.getUint32(9, true);
    const h = data.getUint32(13, true);

    // Pixel data starts at offset 17
    // Data is BGRA from FreeRDP, canvas needs RGBA
    const pixelData = new Uint8Array(buffer, 17);
    const imageData = ctx.createImageData(w, h);
    const dst = imageData.data;

    for (let i = 0; i < pixelData.length; i += 4) {
        dst[i]     = pixelData[i + 2]; // R <- B
        dst[i + 1] = pixelData[i + 1]; // G
        dst[i + 2] = pixelData[i];     // B <- R
        dst[i + 3] = 255;              // A (fully opaque)
    }

    ctx.putImageData(imageData, x, y);
}

// RDP mouse flags
const PTR_FLAGS_MOVE   = 0x0800;
const PTR_FLAGS_DOWN   = 0x8000;
const PTR_FLAGS_BUTTON1 = 0x1000; // Left
const PTR_FLAGS_BUTTON2 = 0x2000; // Right
const PTR_FLAGS_BUTTON3 = 0x4000; // Middle
const PTR_FLAGS_WHEEL   = 0x0200;
const PTR_FLAGS_WHEEL_NEGATIVE = 0x0100;

function setupInput() {
    // Get the scale factor for coordinate mapping
    function getScale() {
        const rect = canvas.getBoundingClientRect();
        return {
            x: sessionWidth / rect.width,
            y: sessionHeight / rect.height,
            offsetX: rect.left,
            offsetY: rect.top
        };
    }

    function sendMouse(e, flags) {
        const scale = getScale();
        const x = Math.round((e.clientX - scale.offsetX) * scale.x);
        const y = Math.round((e.clientY - scale.offsetY) * scale.y);
        if (x < 0 || y < 0 || x >= sessionWidth || y >= sessionHeight) return;

        ws.send(JSON.stringify({
            type: 'mouse',
            x: x,
            y: y,
            flags: flags
        }));
    }

    canvas.addEventListener('mousemove', (e) => {
        sendMouse(e, PTR_FLAGS_MOVE);
    });

    canvas.addEventListener('mousedown', (e) => {
        e.preventDefault();
        let btn = PTR_FLAGS_BUTTON1;
        if (e.button === 2) btn = PTR_FLAGS_BUTTON2;
        if (e.button === 1) btn = PTR_FLAGS_BUTTON3;
        sendMouse(e, PTR_FLAGS_DOWN | btn);
    });

    canvas.addEventListener('mouseup', (e) => {
        e.preventDefault();
        let btn = PTR_FLAGS_BUTTON1;
        if (e.button === 2) btn = PTR_FLAGS_BUTTON2;
        if (e.button === 1) btn = PTR_FLAGS_BUTTON3;
        sendMouse(e, btn);
    });

    canvas.addEventListener('wheel', (e) => {
        e.preventDefault();
        let flags = PTR_FLAGS_WHEEL;
        let delta = Math.round(-e.deltaY / 4);
        if (delta < 0) {
            flags |= PTR_FLAGS_WHEEL_NEGATIVE;
            delta = -delta;
        }
        delta = Math.min(delta, 0xFF);
        flags |= delta;
        sendMouse(e, flags);
    });

    canvas.addEventListener('contextmenu', (e) => e.preventDefault());

    // Keyboard input
    // Only capture when desktop is visible, ignore repeats
    // Track pressed keys to avoid duplicates
    const pressedKeys = new Set();

    document.addEventListener('keydown', (e) => {
        if (!ws || ws.readyState !== WebSocket.OPEN) return;
        if (document.getElementById('desktop').style.display === 'none') return;
        if (e.repeat) return;

        // Intercept Cmd+V / Ctrl+V for clipboard paste
        if ((e.ctrlKey || e.metaKey) && e.code === 'KeyV') {
            e.preventDefault();
            navigator.clipboard.readText().then((text) => {
                if (text) {
                    ws.send(JSON.stringify({ type: 'paste', text: text }));
                }
            }).catch(() => {});
            return;
        }

        // Intercept Cmd+C / Ctrl+C — let it pass to remote as Ctrl+C
        // (copy from remote requires full cliprdr channel, not yet implemented)

        const scanCode = keyToScanCode(e);
        if (scanCode === null) return;
        e.preventDefault();

        // Prevent duplicate key-down
        if (pressedKeys.has(scanCode)) return;
        pressedKeys.add(scanCode);

        let flags = 0;
        if (scanCode > 0xFF) {
            flags |= 0x0100; // KBDFLAGS_EXTENDED
        }
        ws.send(JSON.stringify({
            type: 'key',
            code: scanCode & 0xFF,
            flags: flags,
            down: true
        }));
    });

    document.addEventListener('keyup', (e) => {
        if (!ws || ws.readyState !== WebSocket.OPEN) return;
        if (document.getElementById('desktop').style.display === 'none') return;
        const scanCode = keyToScanCode(e);
        if (scanCode === null) return;
        e.preventDefault();

        pressedKeys.delete(scanCode);

        let flags = 0x8000; // KBDFLAGS_RELEASE
        if (scanCode > 0xFF) {
            flags |= 0x0100; // KBDFLAGS_EXTENDED
        }
        ws.send(JSON.stringify({
            type: 'key',
            code: scanCode & 0xFF,
            flags: flags,
            down: false
        }));
    });
}

// Browser keyCode to RDP scan code mapping
function keyToScanCode(e) {
    const map = {
        'Escape': 0x01, 'Digit1': 0x02, 'Digit2': 0x03, 'Digit3': 0x04,
        'Digit4': 0x05, 'Digit5': 0x06, 'Digit6': 0x07, 'Digit7': 0x08,
        'Digit8': 0x09, 'Digit9': 0x0A, 'Digit0': 0x0B, 'Minus': 0x0C,
        'Equal': 0x0D, 'Backspace': 0x0E, 'Tab': 0x0F,
        'KeyQ': 0x10, 'KeyW': 0x11, 'KeyE': 0x12, 'KeyR': 0x13,
        'KeyT': 0x14, 'KeyY': 0x15, 'KeyU': 0x16, 'KeyI': 0x17,
        'KeyO': 0x18, 'KeyP': 0x19, 'BracketLeft': 0x1A, 'BracketRight': 0x1B,
        'Enter': 0x1C, 'ControlLeft': 0x1D,
        'KeyA': 0x1E, 'KeyS': 0x1F, 'KeyD': 0x20, 'KeyF': 0x21,
        'KeyG': 0x22, 'KeyH': 0x23, 'KeyJ': 0x24, 'KeyK': 0x25,
        'KeyL': 0x26, 'Semicolon': 0x27, 'Quote': 0x28, 'Backquote': 0x29,
        'ShiftLeft': 0x2A, 'Backslash': 0x2B,
        'KeyZ': 0x2C, 'KeyX': 0x2D, 'KeyC': 0x2E, 'KeyV': 0x2F,
        'KeyB': 0x30, 'KeyN': 0x31, 'KeyM': 0x32, 'Comma': 0x33,
        'Period': 0x34, 'Slash': 0x35, 'ShiftRight': 0x36,
        'NumpadMultiply': 0x37, 'AltLeft': 0x38, 'Space': 0x39,
        'CapsLock': 0x3A,
        'F1': 0x3B, 'F2': 0x3C, 'F3': 0x3D, 'F4': 0x3E,
        'F5': 0x3F, 'F6': 0x40, 'F7': 0x41, 'F8': 0x42,
        'F9': 0x43, 'F10': 0x44, 'F11': 0x57, 'F12': 0x58,
        'NumLock': 0x45, 'ScrollLock': 0x46,
        'Numpad7': 0x47, 'Numpad8': 0x48, 'Numpad9': 0x49, 'NumpadSubtract': 0x4A,
        'Numpad4': 0x4B, 'Numpad5': 0x4C, 'Numpad6': 0x4D, 'NumpadAdd': 0x4E,
        'Numpad1': 0x4F, 'Numpad2': 0x50, 'Numpad3': 0x51,
        'Numpad0': 0x52, 'NumpadDecimal': 0x53,
        // Extended keys (0x100 + scan code)
        'NumpadEnter': 0x11C, 'ControlRight': 0x11D,
        'NumpadDivide': 0x135, 'AltRight': 0x138,
        'Home': 0x147, 'ArrowUp': 0x148, 'PageUp': 0x149,
        'ArrowLeft': 0x14B, 'ArrowRight': 0x14D,
        'End': 0x14F, 'ArrowDown': 0x150, 'PageDown': 0x151,
        'Insert': 0x152, 'Delete': 0x153,
        'MetaLeft': 0x15B, 'MetaRight': 0x15C,
    };
    return map[e.code] !== undefined ? map[e.code] : null;
}
