// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/** Host-only panel protocol regression. Run with PanelInput.java on a JVM. */
public final class PanelInputTest {
    private static final int TOUCH = 0x43544449, TIME = 0x4D544449, SENSOR = 0x4E534449;

    private static void require(boolean condition) {
        if (!condition) throw new AssertionError();
    }

    private static void time(ByteBuffer stream, long nanos) {
        require(stream.getInt() == TIME && stream.getLong() == nanos && stream.getLong() == 0);
    }

    private static long nanos(int event) {
        return 1000000L + (event / 2) * 4166667L;
    }

    private static void sample(PanelInput queue, int index) {
        queue.touch(nanos(index), index % 2, index < 2 ? 0 : 1, index, -index);
    }

    private static void backlog() throws Exception {
        final int count = 4096;
        PanelInput queue = new PanelInput();
        for (int i = 0; i < count; i++) sample(queue, i);
        queue.sensor(987, 1, 1, 2, 3, false);
        queue.deviceMotion(990, new float[10]);
        queue.sensor(991, 5, 4, 5, 6, true);
        queue.key(12, 48, false);
        queue.wheel(-3);
        queue.noPictures();
        int size = 20 * (count + count / 2 + 5);
        ByteArrayOutputStream out = new ByteArrayOutputStream(size);
        int writes = 0;
        while (out.size() < size) {
            queue.writeNext(out);
            writes++;
        }
        ByteBuffer in = ByteBuffer.wrap(out.toByteArray()).order(ByteOrder.LITTLE_ENDIAN);
        for (int i = 0; i < count; i++) {
            if (i % 2 == 0) time(in, nanos(i));
            require(in.getInt() == TOUCH && in.getInt() == i % 2 && in.getInt() == (i < 2 ? 0 : 1));
            require(in.getFloat() == i && in.getFloat() == -i);
        }
        time(in, 991);
        require(in.getInt() == SENSOR && in.getInt() == 5);
        require(in.getFloat() == 4 && in.getFloat() == 5 && in.getFloat() == 6);
        int[] controls = {0x594B4449,12,48,0,0, 0x52434449,Float.floatToIntBits(-3),0,0,0,
                          0x504E4449,1,0,0,0};
        for (int field : controls) require(in.getInt() == field);
        require(!in.hasRemaining() && writes <= 128);
        System.out.println(count + " touches plus orientation and controls: " + writes + " writes");
    }

    private static void firstSample(PanelInput queue) throws Exception {
        float[] fields = {0,1,2,3,4,5,6,7,8,9};
        queue.deviceMotion(15, fields);
        fields[0] = -9;
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        queue.writeNext(out);
        ByteBuffer in = ByteBuffer.wrap(out.toByteArray()).order(ByteOrder.LITTLE_ENDIAN);
        time(in, 15);
        require(in.getInt() == 0x4D444449);
        for (int i = 0; i < 10; i++) require(in.getFloat() == i);
        require(in.getInt() == 0 && !in.hasRemaining());
    }

    private static void blockedWriter() throws Exception {
        PanelInput queue = new PanelInput();
        CountDownLatch writing = new CountDownLatch(1), release = new CountDownLatch(1);
        AtomicReference<Throwable> error = new AtomicReference<>();
        OutputStream slow = new OutputStream() {
            @Override public void write(int b) { throw new AssertionError(); }
            @Override public void write(byte[] bytes, int start, int count) throws IOException {
                require(count == 40);
                writing.countDown();
                try {
                    if (!release.await(5, TimeUnit.SECONDS)) throw new IOException("producer blocked");
                } catch (InterruptedException interrupt) { throw new IOException(interrupt); }
            }
        };
        Thread writer = new Thread(() -> {
            try { queue.writeNext(slow); } catch (Throwable failure) { error.set(failure); }
        });
        writer.setDaemon(true);
        writer.start();
        sample(queue, 0);
        require(writing.await(3, TimeUnit.SECONDS));
        sample(queue, 1);
        release.countDown();
        writer.join(3000);
        require(!writer.isAlive() && error.get() == null);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        queue.writeNext(out);
        require(out.size() == 20);
    }

    public static void main(String[] args) throws Exception {
        backlog();
        blockedWriter();
        firstSample(new PanelInput());
        firstSample(new PanelInput());
        System.out.println("panel input passed");
    }
}
