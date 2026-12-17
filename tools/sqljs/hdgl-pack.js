/* HDGL-SQL for sql.js: a database is a store directory (strand files + signs),
 * not one file. These three helpers stand in for sql.js's single-file calls:
 * export() packs the directory into one byte array, new Database(bytes)
 * unpacks it, close() removes it. Pack layout (little endian):
 *   "HDGLSQL1" | u32 files | per file: u16 name length, name, u32 size, bytes */
var HDGL_MAGIC = [72, 68, 71, 76, 83, 81, 76, 49];
function hdglPack(dir) {
    var names = FS.readdir(dir).filter(function (n) { return n !== "." && n !== ".." && FS.isFile(FS.stat(dir + "/" + n).mode); });
    var parts = [], total = 12;
    names.forEach(function (n) {
        var name = intArrayFromString(n, true), data = FS.readFile(dir + "/" + n, { encoding: "binary" });
        parts.push([name, data]); total += 6 + name.length + data.length;
    });
    var out = new Uint8Array(total), dv = new DataView(out.buffer), o = 0;
    out.set(HDGL_MAGIC, 0); o = 8; dv.setUint32(o, parts.length, true); o += 4;
    parts.forEach(function (p) {
        dv.setUint16(o, p[0].length, true); o += 2; out.set(p[0], o); o += p[0].length;
        dv.setUint32(o, p[1].length, true); o += 4; out.set(p[1], o); o += p[1].length;
    });
    return out;
}
function hdglUnpack(dir, data) {
    var b = data instanceof Uint8Array ? data : new Uint8Array(data);
    for (var i = 0; i < 8; i++) if (b[i] !== HDGL_MAGIC[i])
        throw new Error("not an HDGL-SQL export (HDGL-SQL stores are directories; an SQLite file image can't be opened)");
    var dv = new DataView(b.buffer, b.byteOffset, b.byteLength), o = 8, n = dv.getUint32(o, true); o += 4;
    FS.mkdir(dir);
    for (var k = 0; k < n; k++) {
        var nl = dv.getUint16(o, true); o += 2;
        var name = UTF8ArrayToString(b, o, nl); o += nl;
        var sz = dv.getUint32(o, true); o += 4;
        if (name.indexOf("/") >= 0 || name === "." || name === "..") throw new Error("bad name in HDGL-SQL export");
        FS.writeFile(dir + "/" + name, b.subarray(o, o + sz)); o += sz;
    }
}
function hdglRemove(dir) {
    try {
        FS.readdir(dir).forEach(function (n) { if (n !== "." && n !== "..") FS.unlink(dir + "/" + n); });
        FS.rmdir(dir);
    } catch (e) { /* already gone */ }
}
