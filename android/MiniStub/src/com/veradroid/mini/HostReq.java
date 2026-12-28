// SPDX-License-Identifier: GPL-3.0-or-later
package com.veradroid.mini;

import android.content.Context;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;

/**
 * 给宿主发“需要 root 的请求”（host/boot/lib/webadmin.sh 的 wa 通道）。
 * 命令 FIFO（/dev/kfb/ctl/cmd）谁都能写，所以特权动作宿主只认这条路：
 * 请求写进本应用私有目录 files/hostreq/<32 位十六进制>.req（别的应用进不去，宿主核对属主是本应用），
 * FIFO 里只传“wa <编号>”。宿主读完就删请求文件。
 */
final class HostReq {
    private static final String TAG = "VeraDroidMini";
    private static final SecureRandom RNG = new SecureRandom();
    private static final char[] HEX = "0123456789abcdef".toCharArray();
    private static final int MAX_LINE_LEN = 200;

    private HostReq() {}

    static File send(Context c, String line) {
        if (c == null || line == null) return null;
        if (line.isEmpty() || line.length() > MAX_LINE_LEN) return null;
        for (int i = 0; i < line.length(); i++) {
            char ch = line.charAt(i);
            if (ch < 0x20 || ch > 0x7e) {
                Log.w(TAG, "HostReq: rejected non-printable char");
                return null;
            }
        }
        File dir = new File(c.getFilesDir(), "hostreq");
        if (!dir.isDirectory() && !dir.mkdirs()) {
            Log.w(TAG, "HostReq: cannot create " + dir);
            return null;
        }
        byte[] rnd = new byte[16];
        RNG.nextBytes(rnd);
        char[] hexChars = new char[32];
        for (int i = 0; i < 16; i++) {
            int v = rnd[i] & 0xff;
            hexChars[i * 2] = HEX[v >>> 4];
            hexChars[i * 2 + 1] = HEX[v & 0x0f];
        }
        String id = new String(hexChars);
        File req = new File(dir, id + ".req");
        File tmp = new File(dir, id + ".tmp");
        FileOutputStream fos = null;
        boolean ok = false;
        try {
            fos = new FileOutputStream(tmp);
            fos.write((line + "\n").getBytes(StandardCharsets.UTF_8));
            fos.flush();
            fos.close();
            fos = null;
            ok = true;
        } catch (Throwable e) {
            Log.w(TAG, "HostReq: write failed: " + e);
        } finally {
            if (fos != null) {
                try { fos.close(); } catch (Throwable ignored) {}
            }
        }
        if (!ok || !tmp.renameTo(req)) {
            tmp.delete();
            return null;
        }
        KfbBridge.sendCmd("wa " + id);
        return req;
    }
}
