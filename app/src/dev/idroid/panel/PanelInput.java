// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayDeque;

/** A single panel connection's outgoing byte stream. Producers never wait for socket I/O. */
final class PanelInput {
    private static final int TOUCH = 0x43544449, TIME = 0x4D544449;
    private static final int KEY = 0x594B4449, WHEEL = 0x52434449, NO_PICTURES = 0x504E4449;
    private static final int SENSOR = 0x4E534449, DEVICE_MOTION = 0x4D444449;

    private static final class Block {
        final ByteBuffer bytes = ByteBuffer.allocate(1024).order(ByteOrder.LITTLE_ENDIAN);
        int records;
    }

    private final ArrayDeque<Block> pending = new ArrayDeque<>();
    private final ArrayDeque<Block> spare = new ArrayDeque<>(2);
    private int records;
    private long lastTime;

    private ByteBuffer reserve(int size) {
        Block block = pending.peekLast();
        if (block == null || block.bytes.remaining() < size) {
            boolean empty = block == null;
            block = spare.pollFirst();
            if (block == null) block = new Block();
            pending.addLast(block);
            if (empty) notify();
        }
        block.records++;
        records++;
        return block.bytes;
    }

    private ByteBuffer timed(long time, int magic, int size) {
        ByteBuffer bytes = reserve(size + (lastTime == time ? 0 : 20));
        if (lastTime != time) {
            bytes.putInt(TIME).putLong(time).putLong(0);
            lastTime = time;
        }
        return bytes.putInt(magic);
    }

    synchronized void touch(long time, int finger, int phase, float x, float y) {
        timed(time, TOUCH, 20).putInt(finger).putInt(phase).putFloat(x).putFloat(y);
    }

    synchronized void sensor(long time, int sensor, float x, float y, float z, boolean orientation) {
        if (!orientation && records > 8) return;
        timed(time, SENSOR, 20).putInt(sensor).putFloat(x).putFloat(y).putFloat(z);
    }

    synchronized void deviceMotion(long time, float[] values) {
        if (records > 8) return;
        ByteBuffer bytes = timed(time, DEVICE_MOTION, 48);
        for (int i = 0; i < 10; ++i) bytes.putFloat(values[i]);
        bytes.putInt(0);
    }

    synchronized void key(int page, int usage, boolean down) {
        reserve(20).putInt(KEY).putInt(page).putInt(usage).putInt(down ? 1 : 0).putInt(0);
    }

    synchronized void wheel(float turn) {
        reserve(20).putInt(WHEEL).putFloat(turn).putInt(0).putInt(0).putInt(0);
    }

    synchronized void noPictures() {
        reserve(20).putInt(NO_PICTURES).putInt(1).putInt(0).putInt(0).putInt(0);
    }

    void writeNext(OutputStream out) throws IOException, InterruptedException {
        Block block;
        synchronized (this) {
            while (pending.isEmpty()) wait();
            block = pending.removeFirst();
            records -= block.records;
        }
        out.write(block.bytes.array(), 0, block.bytes.position());
        synchronized (this) {
            if (spare.size() < 2) {
                block.bytes.clear();
                block.records = 0;
                spare.addLast(block);
            }
        }
    }
}
