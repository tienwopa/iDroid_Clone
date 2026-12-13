// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The client end of ikernel's panel link (kernel/hostlink.h): frames, the panel's power
 * state and the motion sensors iOS wants come in, touches, button changes and the sensors'
 * samples (MotionSensors) go out. Reconnects for as long as it runs.
 */
final class PanelLink {
    /** The port a system serves the link on unless another program has it (Kernel.panelPort). */
    static final int PORT = 27042;
    private static final int FRAME = 0x42464449;  // 'IDFB'
    static final int POWER = 0x57504449;  // 'IDPW': also the first thing a server sends
    private static final int TOUCH = 0x43544449;  // 'IDTC'
    private static final int KEY = 0x594B4449;    // 'IDKY'
    private static final int KEYBOARD = 0x424B4449; // 'IDKB'
    private static final int KEYBOARD_KEY = 0x4b4b4449; // 'IDKK'
    private static final int KEYBOARD_LEDS = 0x4C4B4449; // 'IDKL'
    private static final int WHEEL = 0x52434449;  // 'IDCR'
    private static final int NO_PICTURES = 0x504E4449;  // 'IDNP'
    private static final int SENSOR_RATE = 0x52534449;  // 'IDSR'
    private static final int SENSOR = 0x4E534449;       // 'IDSN'
    private static final int DEVICE_MOTION = 0x4D444449;  // 'IDDM'
    private static final int GAMEPAD_DEVICE = 0x44474449; // 'IDGD'
    private static final int GAMEPAD = 0x50474449;        // 'IDGP'
    private static final int MOUSE_DEVICE = 0x444D4449;   // 'IDMD'
    private static final int MOUSE_REPORT = 0x524D4449;   // 'IDMR'
    private static final int GAMEPAD_LIGHTS = 0x4c474449; // 'IDGL'
    private static final int GAMEPAD_MOTOR = 0x56474449;  // 'IDGV'
    private static final int GAMEPAD_SENSOR = 0x53474449; // 'IDGS'
    private static final int GAMEPAD_TOUCH = 0x54474449;  // 'IDGT'
    private static final int GAMEPAD_COLOR = 0x43474449;  // 'IDGC'
    private static final int GAMEPAD_ENABLE = 0x45474449; // 'IDGE'
    volatile int panelOrientation = 1;

    static final int DOWN = 0, MOVE = 1, UP = 2, CANCEL = 3;
    /** HID usage pages. */
    static final int PAGE_KEYBOARD = 0x07, PAGE_CONSUMER = 0x0C;
    /** HID consumer page usages of the phone's buttons. */
    static final int USAGE_POWER = 0x30, USAGE_VOLUME_UP = 0xE9, USAGE_VOLUME_DOWN = 0xEA;
    /** A watch's Digital Crown, pressed (a phone's Home button). */
    static final int USAGE_HOME = 0x40;

    interface Listener {
        /** A frame: width * height RGBA pixels in `pixels` (valid until the call returns). */
        void onFrame(int width, int height, ByteBuffer pixels);
        void onPower(boolean on);
        /** How often iOS draws at most, a second: what this screen should refresh at. */
        void onRefreshRate(int hz);
        void onConnection(PanelLink source, int connection); // zero when disconnected
    }

    private final Listener listener;
    final Gamepad gamepad;
    private final android.content.Context context;
    private MotionSensors sensors;
    private final PanelOutput outgoing = new PanelOutput();
    private int connection;
    private boolean inputReady;  // UI thread has reset its input state for this connection
    private volatile boolean running = true;
    private boolean started;
    private int port = PORT;
    private Socket socket;
    private OutputStream output;
    private volatile boolean ringer = true;  // the ring/silent switch: at ring (ringer())
    final Keyboard keyboard = new Keyboard(this);
    private Thread reader, writer;

    PanelLink(Listener listener, android.content.Context context, Gamepad gamepad) {
        this.listener = listener;
        this.context = context;
        this.gamepad = gamepad;
        gamepad.bind(this);
    }

    synchronized void start(int port) {
        if (!running || started || port <= 0) return;
        this.port = port;
        started = true;
        sensors = new MotionSensors(context, this);
        reader = new Thread(this::readLoop, "panel-link-in");
        writer = new Thread(this::writeLoop, "panel-link-out");
        reader.start();
        writer.start();
    }

    void stop() {
        Socket s;
        Thread r, w;
        MotionSensors ms;
        synchronized (this) {
            running = false;
            inputReady = false;
            s = socket;
            r = reader;
            w = writer;
            ms = sensors;
        }
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (r != null) r.interrupt();
        if (w != null) w.interrupt();
        if (ms != null) ms.quit();
    }

    synchronized boolean beginInput(int generation) {
        if (!running || socket == null || generation != connection) return false;
        inputReady = true;
        return true;
    }

    /**
     * A touch change that happened at `nanos` of the monotonic clock (a MotionEvent's time);
     * 0: now, as the server gets it.
     */
    synchronized void touch(long nanos, int finger, int phase, float x, float y) {
        if (!inputReady) return;
        sample(nanos, TOUCH).putInt(finger).putInt(phase).putFloat(x).putFloat(y);
    }

    /** A motion sensor's sample (MotionSensors), taken at `nanos` of the monotonic clock. */
    synchronized void sensor(long nanos, int sensor, float x, float y, float z) {
        if (sensor == MotionSensors.ORIENTATION && x >= 1 && x <= 4) panelOrientation = (int) x;
        // A stalled writer must not build a backlog of samples ahead of touches. The
        // orientation is sent only when it changes: never left out.
        if (!running || socket == null || (sensor != MotionSensors.ORIENTATION && outgoing.size() > 8)) return;
        sample(nanos, SENSOR).putInt(sensor).putFloat(x).putFloat(y).putFloat(z);
    }

    /** Device motion: attitude x, y, z, w, rotation rate, user acceleration (hostlink.h). */
    synchronized void deviceMotion(long nanos, float[] m) {
        if (!running || socket == null || outgoing.size() > 8) return;
        ByteBuffer b = sample(nanos, DEVICE_MOTION);
        for (float v : m) b.putFloat(v);
        b.putInt(0);
    }

    // Callers hold the link lock until the whole sample is in the buffer.
    private ByteBuffer sample(long nanos, int magic) {
        if (outgoing.size() == 0) notifyAll();
        return outgoing.sample(nanos, magic);
    }

    void key(int usage, boolean down) {
        hidKey(PAGE_CONSUMER, usage, down);
    }

    /** Sends a HID key press/release on any usage page (0x07 keyboard, 0x0C consumer). */
    synchronized void hidKey(int page, int usage, boolean down) {
        if (!running || socket == null) return;
        packet(KEY).putInt(page).putInt(usage).putInt(down ? 1 : 0).putInt(0);
    }

    /** The ring/silent switch's position: at ring, or at silent. Each new server is told it. */
    void ringer(boolean ring) {
        ringer = ring;
        sendRinger();
    }

    private void sendRinger() {  // the telephony page's Ringer key, down at ring
        hidKey(0x0B, 0x2E, ringer);
    }

    synchronized void keyboardKey(long nanos, int slot, int page, int usage, boolean down) {
        if (!running || socket == null) return;
        sample(nanos, KEYBOARD_KEY).putInt(slot).putInt(page).putInt(usage).putInt(down ? 1 : 0);
    }

    synchronized void gamepadDevice(int slot, int vendor, int product, String name, String uuid, int flags) {
        if (socket != null) send(devicePacket(GAMEPAD_DEVICE, slot, vendor, product, flags, uuid, name));
    }

    synchronized void keyboardDevice(int slot, android.view.InputDevice device, String uuid, int flags) {
        if (socket == null) return;
        send(devicePacket(KEYBOARD, slot, device == null ? 0 : device.getVendorId(),
                device == null ? 0 : device.getProductId(), flags, uuid, device == null ? null : device.getName()));
    }

    synchronized void mouseDevice(int slot, MouseState.Device device) {
        if (!inputReady) return;
        send(device == null ? devicePacket(MOUSE_DEVICE, slot, 0, 0, 0, null, null)
                : devicePacket(MOUSE_DEVICE, slot, device.vendor, device.product, device.flags(), device.uuid, device.name));
    }

    private static ByteBuffer devicePacket(int magic, int slot, int vendor, int product, int flags, String uuid, String name) {
        ByteBuffer b = ByteBuffer.allocate(188).order(ByteOrder.LITTLE_ENDIAN).putInt(magic).putInt(slot);
        if (name != null) {
            b.putInt(vendor).putInt(product).putInt(flags);
            b.put(uuid.getBytes(java.nio.charset.StandardCharsets.US_ASCII));
            b.position(60);
            b.limit(187); // leave a NUL and do not split a multibyte character
            java.nio.charset.StandardCharsets.UTF_8.newEncoder().encode(java.nio.CharBuffer.wrap(name), b, true);
        }
        return b;
    }

    /**
     * A game controller's state (hostlink.h's 'IDGP'): slot in the high byte of buttons,
     * then the sticks' x and y (-1..1, y positive up) and the triggers (0..1).
     */
    synchronized void gamepad(long nanos, int slot, int buttons, float lx, float ly, float rx, float ry, float lt, float rt) {
        if (!running || socket == null) return;
        sample(nanos, GAMEPAD).putInt(slot << 24 | buttons)
                .putFloat(lx).putFloat(ly).putFloat(rx).putFloat(ry).putFloat(lt).putFloat(rt);
    }

    synchronized void gamepadSensor(long nanos, int slot, int sensor, float x, float y, float z) {
        if (!running || socket == null || outgoing.size() > 8) return;
        sample(nanos, GAMEPAD_SENSOR).putInt(slot << 24 | sensor).putFloat(x).putFloat(y).putFloat(z);
    }

    synchronized void gamepadTouch(long nanos, int slot, int contacts, float x, float y, float x2, float y2) {
        if (!running || socket == null) return;
        sample(nanos, GAMEPAD_TOUCH).putInt(slot << 24 | contacts).putFloat(x).putFloat(y).putFloat(x2).putFloat(y2);
    }

    /** A wheel's turn (a watch's Digital Crown), in a scroll event's units: positive scrolls down. */
    synchronized void wheel(float turn) {
        if (!running || socket == null) return;
        packet(WHEEL).putFloat(turn).putInt(0).putInt(0).putInt(0);
    }

    synchronized void mouseReport(long nanos, int slot, int buttons, float dx, float dy, float sx, float sy) {
        if (!inputReady) return;
        if (outgoing.size() == 0) notifyAll();
        outgoing.mouse(nanos, MOUSE_REPORT, slot, buttons, dx, dy, sx, sy);
    }

    private ByteBuffer packet(int magic) {
        if (outgoing.size() == 0) notifyAll();
        return outgoing.packet(magic);
    }

    private synchronized void send(ByteBuffer packet) {
        if (socket == null || !running) return;
        if (outgoing.size() == 0) notifyAll();
        outgoing.add(packet.array());
    }

    private void readLoop() {
        ByteBuffer pixels = null;
        byte[] header = new byte[16];
        while (running) {
            boolean notified = false;
            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress("127.0.0.1", port), 1000);
                s.setTcpNoDelay(true);
                OutputStream out = s.getOutputStream();
                synchronized (this) {
                    if (!running) break;
                    connection++;
                    socket = s;
                    output = out;
                    // The pictures the GPU's host shows come as its buffers (DisplayLink), not here.
                    if (DisplayLink.LOADED) packet(NO_PICTURES).putInt(1).putInt(0).putInt(0).putInt(0);
                }
                sendRinger();
                keyboard.connected();
                gamepad.connected(this);
                listener.onConnection(this, connection);
                notified = true;
                DataInputStream in = new DataInputStream(s.getInputStream());
                while (running) {
                    in.readFully(header);
                    ByteBuffer h = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
                    int magic = h.getInt(), a = h.getInt(), b = h.getInt();
                    if (magic == POWER) {
                        if (b > 0) listener.onRefreshRate(b);
                        listener.onPower(a != 0);
                    } else if (magic == KEYBOARD_LEDS) {
                        keyboard.leds(a, b);
                    } else if (magic == GAMEPAD_LIGHTS) {
                        gamepad.playerLights(this, h.getInt(), a);
                    } else if (magic == GAMEPAD_COLOR) {
                        gamepad.color(this, h.getInt(), a);
                    } else if (magic == GAMEPAD_ENABLE) {
                        gamepad.motionEnabled(this, h.getInt(), a != 0);
                    } else if (magic == GAMEPAD_MOTOR) {
                        gamepad.vibrate(this, h.getInt(), a, b);
                    } else if (magic == SENSOR_RATE) {
                        sensors.rate(a, b);
                    } else if (magic == FRAME && a > 0 && b > 0 && a <= 8192 && b <= 8192) {
                        int size = a * b * 4;
                        if (pixels == null || pixels.capacity() != size) pixels = ByteBuffer.allocate(size);
                        in.readFully(pixels.array(), 0, size);
                        pixels.rewind();
                        listener.onFrame(a, b, pixels);
                    } else {
                        throw new IOException("unexpected message " + Integer.toHexString(magic));
                    }
                }
            } catch (IOException e) {
                // Not running yet, or gone: try again.
            } finally {
                sensors.off();
                synchronized (this) {
                    socket = null;
                    output = null;
                    outgoing.clear();
                    inputReady = false;
                }
                keyboard.disconnected();
                gamepad.disconnected(this);
                if (notified) listener.onConnection(this, 0);
            }
            try {
                Thread.sleep(500);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private void writeLoop() {
        PanelOutput.Batch batch = null;
        while (running) {
            try {
                // Dequeue and select the socket together. A reconnect in between
                // must never deliver the old link's button or touch to a new peer.
                OutputStream out;
                synchronized (this) {
                    if (batch != null) outgoing.recycle(batch);
                    while (running && outgoing.size() == 0) wait();
                    if (!running) return;
                    batch = outgoing.removeFirst();
                    out = output;
                }
                batch.writeTo(out);  // unbuffered socket; never wait to fill a batch
            } catch (InterruptedException e) {
                return;
            } catch (IOException e) {
                // The reader notices the broken connection and reconnects.
            }
        }
    }
}
