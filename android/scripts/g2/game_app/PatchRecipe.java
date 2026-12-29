package dev.unchartedg2.game;

import java.io.File;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.function.Predicate;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** Writes patches only when every changed range matches the prepared guest executable. */
final class PatchRecipe {
    private PatchRecipe() {}

    static byte[] build(JSONObject json, File boot, int width, int height) {
        try (RandomAccessFile f = new RandomAccessFile(boot, "r")) {
            byte[] head = new byte[16];
            f.readFully(head);
            long imageSize = ByteBuffer.wrap(head, 8, 8).order(ByteOrder.LITTLE_ENDIAN).getLong();
            long imageAt = f.length() - imageSize;
            if (imageSize <= 0 || imageAt < head.length) return null;
            long base = Long.decode(json.getString("base"));
            JSONArray writes = json.getJSONArray("writes");
            MessageDigest sha = MessageDigest.getInstance("SHA-256");
            List<long[]> places = new ArrayList<>();
            List<byte[]> contents = new ArrayList<>();
            int total = 0;
            for (int i = 0; i < writes.length(); i++) {
                JSONObject w = writes.getJSONObject(i);
                if (w.optString("when").equals("below_1080p") && height >= 1080) continue;
                long offset = Long.decode(w.getString("address")) - base;
                int length = w.getInt("length");
                if (offset < 0 || length <= 0 || length > 4096 || offset > imageSize - length) return null;
                for (long[] range : places)
                    if (offset < range[0] + range[1] && range[0] < offset + length) return null;
                byte[] data = new byte[length];
                f.seek(imageAt + offset);
                f.readFully(data);
                if (!hex(sha.digest(data)).equals(w.getString("sha256"))) return null;
                JSONArray edits = w.optJSONArray("edits");
                for (int j = 0; edits != null && j < edits.length(); j++) {
                    JSONObject e = edits.getJSONObject(j);
                    byte[] b = unhex(e.getString("bytes"));
                    System.arraycopy(b, 0, data, e.getInt("offset"), b.length);
                }
                JSONArray fields = w.optJSONArray("fields");
                for (int j = 0; fields != null && j < fields.length(); j++) {
                    JSONObject fd = fields.getJSONObject(j);
                    String formula = fd.getString("value");
                    int value = formula.equals("W") ? width : formula.equals("H") ? height
                              : formula.equals("W/8") ? width / 8 : formula.equals("H/4") ? height / 4 : -1;
                    if (value < 0) return null;
                    int at = fd.getInt("offset"), bytes = fd.getInt("width");
                    for (int k = 0; k < bytes; k++) data[at + k] = (byte) (value >> (8 * k));
                }
                places.add(new long[] {offset, length});
                contents.add(data);
                total += length;
            }
            ByteBuffer out = ByteBuffer.allocate(24 + places.size() * 16 + total).order(ByteOrder.LITTLE_ENDIAN);
            out.put("BBPATCH2".getBytes("US-ASCII")).putLong(base).putLong(places.size());
            for (int i = 0; i < places.size(); i++)
                out.putLong(places.get(i)[0]).putLong(places.get(i)[1]).put(contents.get(i));
            return out.array();
        } catch (Exception e) {
            return null;
        }
    }

    static String hex(byte[] bytes) {
        StringBuilder s = new StringBuilder();
        for (byte b : bytes) s.append(String.format(Locale.ROOT, "%02x", b));
        return s.toString();
    }

    static byte[] unhex(String s) {
        byte[] out = new byte[s.length() / 2];
        for (int i = 0; i < out.length; i++) out[i] = (byte) Integer.parseInt(s.substring(2 * i, 2 * i + 2), 16);
        return out;
    }

    static byte[] spiderMan(JSONObject catalog, File boot, int width, int height,
                            Predicate<String> enabled, List<String> skipped,
                            List<String> included) throws JSONException {
        return spiderMan(catalog, boot, width, height, enabled, skipped, included, false);
    }

    static byte[] spiderMan(JSONObject catalog, File boot, int width, int height,
                            Predicate<String> enabled, List<String> skipped,
                            List<String> included, boolean aotBaseline) throws JSONException {
        String base = catalog.getString("base");
        JSONArray patches = catalog.getJSONArray("patches");
        // Choose one layout for the whole preset. The original layout keeps its
        // own per-range checks and cached AOT baseline. New layouts never inherit
        // old addresses, even when an optional group fails verification.
        JSONObject groups = null;
        JSONArray revisions = catalog.optJSONArray("revisions");
        for (int r = 0; revisions != null && r < revisions.length(); r++) {
            JSONObject revision = revisions.getJSONObject(r);
            JSONArray checks = revision.getJSONArray("checks");
            if (checks.length() == 0 || build(new JSONObject().put("base", base)
                    .put("writes", checks), boot, width, height) == null) continue;
            if (groups != null) return null;
            groups = revision.getJSONObject("groups");
        }
        JSONArray writes = new JSONArray();
        List<String> labels = new ArrayList<>();
        boolean resolutionMatched = false;
        for (int i = 0; i < patches.length(); i++) {
            JSONObject patch = patches.getJSONObject(i);
            String id = patch.getString("id");
            boolean isResolution = patch.has("height");
            if (isResolution ? patch.getInt("height") != height : !enabled.test(id)) continue;
            JSONArray group = groups != null ? groups.optJSONArray(id) : patch.getJSONArray(
                    aotBaseline && patch.has("aotBaselineWrites") ? "aotBaselineWrites" : "writes");
            if (group == null || group.length() == 0 || build(new JSONObject().put("base", base).put("writes", group), boot, width, height) == null) {
                skipped.add(patch.getString("label"));
                continue;
            }
            for (int j = 0; j < group.length(); j++) writes.put(group.getJSONObject(j));
            labels.add(patch.getString("label"));
            if (isResolution) resolutionMatched = true;
        }
        if (!resolutionMatched) return null;
        byte[] result = build(new JSONObject().put("base", base).put("writes", writes), boot, width, height);
        if (result != null) included.addAll(labels);
        return result;
    }
}
