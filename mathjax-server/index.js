const crypto = require('crypto');
const express = require('express');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { createTexEngine, getSvgExSize, xmlAttr, REF_EM } = require('./tex-engine.js');
const { TexPool } = require('./tex-pool.js');

// 服务端整体降到较低优先级：算公式不能和界面抢 CPU。必须放在 require('@resvg/resvg-js') 与
// 创建 worker 之前：设备上界面进程与服务端同为 nice 0，而 Linux 线程继承创建者的 nice。
const niceness = parseInt(process.env.MATHJAX_NICE === undefined ? '5' : process.env.MATHJAX_NICE, 10);
let nicenessApplied = 0;
if (!isNaN(niceness) && niceness > 0) {
    try {
        os.setPriority(0, niceness);
        nicenessApplied = niceness;
    } catch (err) { /* 没有权限就保持默认优先级 */ }
}

let Resvg;
let renderAsync;
try {
    ({ Resvg, renderAsync } = require('@resvg/resvg-js'));
    if (typeof renderAsync !== 'function') {
        // 老版本 binding 没有异步入口：退回同步渲染（只是不再并行）。
        renderAsync = null;
    }
} catch (err) {
    console.error('致命错误：无法加载 @resvg/resvg-js native 模块。');
    console.error('请确保已安装正确的平台原生包：');
    console.error('  npm install @resvg/resvg-js-linux-arm64-gnu  (词典笔)');
    console.error('  npm install @resvg/resvg-js-linux-x64-gnu   (x86_64 Linux)');
    console.error('  npm install @resvg/resvg-js-darwin-arm64     (macOS ARM)');
    console.error('');
    console.error(`原始错误：${err.message}`);
    process.exit(1);
}

const DEBUG = process.env.DEBUG === '1' || process.env.DEBUG === 'true';
const log = DEBUG ? console.log.bind(console) : () => { };

// --- 屏幕与渲染限制 ---
const SCREEN_WIDTH = 320;
const SCREEN_HEIGHT = 170;
const MIN_PNG_DIM = 16;
const MAX_LATEX_LENGTH = 4000;
const MAX_RENDER_WIDTH = 300;    // 单张公式图的最大宽度
const MAX_WRAP_LINES = 8;        // 单个公式最多拆成几行
const LINE_GAP = 4;              // 换行后行与行的间距（客户端用同一个值）
const RENDERER_VERSION = 3;      // 3 = 默认改用设备上的系统字体渲染中文（不再随包分发字体）
                                 // 2 = 统一基准字号 + 长公式换行（客户端据此提示旧服务）
const RATE_LIMIT_PER_SECOND = 100; // 一条长回答可能带几十个公式，限流只用来兜住失控客户端

// --- 公式里的中文字体 ---
// 背景：MathJax 只为自己字体里没有的字（中文等）输出 <text font-family="serif">，数学符号/字母
// 一律是 <path>。resvg 找不到字形就把这些 <text> 整段丢掉——真机上
// \boxed{D.\ Y\text{ 的转化率为 }60\%} 会只剩 "D. Y" 和 "60%"，中文全没了。
//
// 设备**自带**中文字体：/usr/share/fonts 是指向 /usr/lib/fonts 的符号链接，里面有
// NotoSansSC-*.otf 与 HYQiHei-*.ttf（fc-list 也能列出 "Noto Sans SC"、"汉仪旗黑"）。
// resvg-js 2.6.2 打开了 fontdb 的 fontconfig feature：它自己解析 /etc/fonts/fonts.conf、
// 跟随符号链接、递归扫描，不需要 fontconfig cache，因此默认就直接用系统字体
// （loadSystemFonts: true），服务端不再随包分发任何字体文件。
// 实测：一个完全不做字体处理的旧版服务端在真机上渲染 \text{中文测试} 正常（118×28，
// 1018 个墨迹点），说明这条路本来就走得通。
//
// 系统字体是默认值；只有明确给了字体文件（MATHJAX_FONT，或设备目录里放好的同名文件）时才
// 改用它，留给那些确实没有中文字体的设备（换了固件/精简系统）：这时才把 SVG 里 <text> 的
// font-family 指到该字体的真实 family 上。这条链路上可能失败的环节：
//   1. 显式字体只认真实文件路径：MATHJAX_FONT、/userdata/PenMods、/userdisk/PenMods，以及可写
//      目录里已经落盘好的副本；pkg 快照里的路径不再是候选（已经不打包装字体了）；
//   2. 找到的字体先原子复制进一个可写目录（MATHJAX_FONT_DIR → os.tmpdir() → /userdata/PenMods
//      → /userdisk/PenMods，成功为止；os.tmpdir() 在设备上可能是 /tmp，空间小甚至只读）；
//      已存在且大小一致就直接复用，最终路径进日志与 /health；
//   3. 落盘必须原子（先写 .tmp 校验大小再 rename），否则重启时可能读到半截文件；
//   4. 字体判定只做一次：成功/失败都定下来，不会每个请求重试；
//   5. 字体不可用只意味着"没有中文"，绝不因此让渲染失败，其它公式照常出图；
//   6. family 名不靠硬编码猜：直接解析字体 name 表拿真实 family，再用 resvg 真渲染一个"汉"字
//      看有没有墨迹来确认（probeCjkInk），确认通过的名字才写进 SVG 与 /health。
const SYSTEM_FONT_FAMILY = 'Noto Sans SC';   // 设备自带的中文字体族，作为 resvg 的 defaultFontFamily
const CJK_FONT_FILE = 'wqy-microhei.ttc';    // 用户自己放字体文件时沿用的文件名（不再随包分发）
const CJK_FONT_FAMILY_FALLBACK = 'WenQuanYi Micro Hei';   // name 表读不出来时的兜底名，仍要过探针

const server = { instance: null, port: 0, texPool: null };

// 中文字体状态机：pending → file / system / failed。任何一步定下来就不会再重来。
//   file   —— 用了显式指定的字体文件，path/family 可用，SVG 里的 <text> 会改写成 family
//   system —— 用了设备自带的系统字体（默认路径），SVG 保持 MathJax 原样，交给 fontconfig 兜住
//   failed —— 两条路都不通，中文会是空白（reason 说明原因）
const fontState = {
    status: 'pending',   // pending | file | system | failed
    path: null,          // 显式字体落盘后的真实文件路径（给 resvg 的 fontFiles）
    family: null,        // 实测能画出汉字的 family 名（写进 SVG 的 <text> 与 resvg 缺省族）
    dir: null,           // 最终选中的可写目录（仅 file 模式）
    source: null,        // 显式字体数据从哪读到的（仅 file 模式）
    cached: false,       // 是否复用了上一次落盘出来的副本
    fileReason: null,    // 显式字体没用上的原因（仅日志；完全没给字体文件时为 null）
    reason: null,        // 中文整体不可用的原因（cjkFont=false 时进 /health）
    verdict: null        // 判定依据（探针渲染结果，便于排查）
};

// 可写目录候选：环境变量 → os.tmpdir() → 设备上两个一定存在的 PenMods 目录
function fontDirCandidates() {
    const raw = [];
    if (process.env.MATHJAX_FONT_DIR) raw.push(process.env.MATHJAX_FONT_DIR);
    try { raw.push(os.tmpdir()); } catch (err) { /* os.tmpdir() 在某些环境下会抛 */ }
    raw.push('/userdata/PenMods', '/userdisk/PenMods');
    const dirs = [];
    for (const dir of raw) {
        if (typeof dir === 'string' && dir !== '' && dirs.indexOf(dir) < 0) dirs.push(dir);
    }
    return dirs;
}

// 显式字体文件的候选来源（按可靠性排序）：MATHJAX_FONT 指定的路径优先，其次是设备上放好的同名
// 文件，最后是可写目录里上一次落盘出来的副本（临时目录还在时能省一次读）。
// 不再包含 __dirname / process.cwd() 下的打包字体：服务端已经不随包分发字体了。
function fontSourceCandidates() {
    const list = [
        process.env.MATHJAX_FONT,
        '/userdata/PenMods/' + CJK_FONT_FILE,
        '/userdisk/PenMods/' + CJK_FONT_FILE
    ];
    for (const dir of fontDirCandidates()) list.push(path.join(dir, CJK_FONT_FILE));
    return list.filter((item) => typeof item === 'string' && item !== '');
}

// 从 TTF/TTC 的 name 表里读出真实的 family 名（nameID 1 = family，nameID 16 = typographic family）。
// 只读字体集合里的第一份字体；解析失败返回 []，不影响后面用兜底名字。
function readFontFamilyNames(buf) {
    try {
        const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
        const offsets = [];
        if (buf.readUInt32BE(0) === 0x74746366) {           // 'ttcf'
            const numFonts = dv.getUint32(8);
            if (numFonts === 0 || numFonts > 64) return [];
            for (let i = 0; i < numFonts; i++) offsets.push(dv.getUint32(12 + i * 4));
        } else {
            offsets.push(0);
        }
        const utf16be = (start, len) => {
            let text = '';
            for (let i = 0; i + 1 < len; i += 2) text += String.fromCharCode((buf[start + i] << 8) | buf[start + i + 1]);
            return text;
        };
        const offset = offsets[0];
        const numTables = dv.getUint16(offset + 4);
        for (let t = 0; t < numTables; t++) {
            const record = offset + 12 + t * 16;
            if (buf.toString('latin1', record, record + 4) !== 'name') continue;
            const tableOffset = dv.getUint32(record + 8);
            const count = dv.getUint16(tableOffset + 2);
            const stringsOffset = dv.getUint16(tableOffset + 4);
            const names = [];
            for (let n = 0; n < count; n++) {
                const item = tableOffset + 6 + n * 12;
                const platform = dv.getUint16(item);
                const nameId = dv.getUint16(item + 6);
                if (nameId !== 1 && nameId !== 16) continue;   // family / typographic family
                const len = dv.getUint16(item + 8);
                const start = tableOffset + stringsOffset + dv.getUint16(item + 10);
                if (len === 0 || start + len > buf.length) continue;
                const name = (platform === 3 || platform === 0)
                    ? utf16be(start, len)
                    : buf.toString('latin1', start, start + len);
                if (name !== '' && names.indexOf(name) < 0) names.push(name);
            }
            return names;
        }
        return [];
    } catch (err) {
        return [];
    }
}

// 真渲染一个"汉"字数墨迹点。只判断"文件存在/加载没报错"是不够的：
// 真正的故障是字体在、但 resvg 拿不到字形，输出一片空白（系统字体与指定字体都会这样）。
// fontOptions 是 resvg 的 font 配置：指定字体时喂 fontFiles，系统字体时为 fontFiles: []。
// 已知盲区：只数墨迹点认不出字体里的 .notdef 方框——字体完全没有汉字、但带 .notdef 时，
// "汉"会画成方框、同样有墨迹，探针会通过（实测 MATHJAX_FONT 指到 DejaVu Sans 就是 4 个方框）。
function probeCjkInk(family, fontOptions) {
    const svg = '<svg xmlns="http://www.w3.org/2000/svg" width="48" height="48">'
        + '<rect width="48" height="48" fill="#000000"/>'
        + '<g fill="#ffffff"><text x="4" y="34" font-size="28" font-family="' + xmlAttr(family) + '">汉</text></g>'
        + '</svg>';
    const image = new Resvg(svg, {
        font: Object.assign({}, fontOptions, { defaultFontFamily: family })
    }).render();
    const pixels = image.pixels;
    let ink = 0;
    for (let i = 0; i < pixels.length; i += 4) {
        if (pixels[i] > 128) ink++;
    }
    return ink;
}

// 原子落盘：已存在且大小一致就直接复用，否则写 .tmp → 校验大小 → rename。
// 任何一步失败都清掉 .tmp：设备上 /tmp 可能很小，失败还留下半个大文件会雪上加霜。
function dropFontFile(dir, data) {
    const target = path.join(dir, CJK_FONT_FILE);
    try {
        if (fs.statSync(target).size === data.length) return { path: target, cached: true };
    } catch (err) { /* 不存在或不完整，往下走重写 */ }
    try { fs.mkdirSync(dir, { recursive: true }); } catch (err) { /* 目录已存在最常见，真不可写由下面写文件报错 */ }
    const tmp = `${target}.${process.pid}.tmp`;
    try {
        fs.writeFileSync(tmp, data);
        if (fs.statSync(tmp).size !== data.length) throw new Error('写入不完整');
        fs.renameSync(tmp, target);
    } catch (err) {
        try { fs.unlinkSync(tmp); } catch (cleanupErr) { /* 可能压根没建成 */ }
        throw err;
    }
    return { path: target, cached: false };
}

/**
 * 找一份显式指定的中文字体文件并确认它真的能画出中文：读候选来源 → 原子落盘到可写目录 →
 * 解析 name 表拿真实 family → 用 resvg 真渲染一个"汉"字验证。
 * 没有文件、或验证不过都返回 false（原因记在 fontState.fileReason），由调用方退回系统字体。
 * 成功时 status='file'，path/family 可用。
 */
function useExplicitFont() {
    // 一、读字体数据（MATHJAX_FONT / 设备目录里放好的同名文件 / 上次落盘的副本）
    let data = null;
    const readErrors = [];
    for (const candidate of fontSourceCandidates()) {
        try {
            const buf = fs.readFileSync(candidate);
            if (buf.length < 1024) { readErrors.push(`${candidate}(内容过小)`); continue; }
            data = buf;
            fontState.source = candidate;
            break;
        } catch (err) {
            readErrors.push(`${candidate}(${err.code || err.message})`);
        }
    }
    if (!data) {
        log(`没有显式中文字体文件，使用系统字体（已试 ${readErrors.slice(0, 3).join('、')}${readErrors.length > 3 ? ' 等' : ''}）`);
        return false;
    }

    // 二、落盘到第一个写得进去的目录（只做一次）
    const writeErrors = [];
    let extracted = null;
    for (const dir of fontDirCandidates()) {
        try {
            extracted = dropFontFile(dir, data);
            fontState.dir = dir;
            break;
        } catch (err) {
            writeErrors.push(`${dir}(${err.code || err.message})`);
        }
    }
    if (!extracted) {
        fontState.fileReason = `字体落盘失败，目录都不可写：${writeErrors.join('、')}`;
        return false;
    }
    fontState.path = extracted.path;
    fontState.cached = extracted.cached;

    // 三、确定 family：先用 name 表里读到的真名，再兜底硬编码名，逐个真渲染验证
    const candidates = readFontFamilyNames(data);
    if (candidates.indexOf(CJK_FONT_FAMILY_FALLBACK) < 0) candidates.push(CJK_FONT_FAMILY_FALLBACK);
    const probeErrors = [];
    for (const family of candidates) {
        try {
            const ink = probeCjkInk(family, { fontFiles: [extracted.path], loadSystemFonts: false });
            if (ink > 0) {
                fontState.family = family;
                fontState.status = 'file';
                fontState.verdict = `指定字体探针渲染 "汉" 得到 ${ink} 个墨迹点`;
                return true;
            }
            probeErrors.push(`${family}(无墨迹)`);
        } catch (err) {
            probeErrors.push(`${family}(${err.message})`);
        }
    }
    fontState.fileReason = `字体已落盘到 ${extracted.path}，但 resvg 没能用它渲染出中文：${probeErrors.join('、')}`;
    return false;
}

/**
 * 决定用哪种字体：优先显式指定的字体文件，没有或不可用就用设备上的系统字体（默认路径）。
 * 整条流程只跑一次（含失败），返回 fontState：
 *   status==='file'   指定字体可用，path/family 是实测结果；
 *   status==='system' 系统字体可用，family 是缺省族名；
 *   status==='failed' 两条路都不通，中文会空白，reason 说明原因。
 */
function ensureCjkFont() {
    if (fontState.status !== 'pending') return fontState;
    fontState.status = 'failed';   // 先钉成 failed：任何异常路径都不会变成每次请求重试

    try {
        // 一、显式指定的字体文件优先（留给确实没有中文字体的设备）
        if (!useExplicitFont()) {
            // 二、默认路径：设备自带的系统字体（/usr/lib/fonts 里的 Noto Sans SC / HYQiHei）。
            //     同一个探针：连系统字体都画不出汉字的机器要如实报出来，客户端才会提示换字体。
            if (fontState.fileReason)
                console.warn(`警告：指定的中文字体不可用（${fontState.fileReason}），改用系统字体。`);
            const ink = probeCjkInk(SYSTEM_FONT_FAMILY, systemFontOptions());
            if (ink > 0) {
                fontState.status = 'system';
                fontState.family = SYSTEM_FONT_FAMILY;
                fontState.verdict = `系统字体探针渲染 "汉" 得到 ${ink} 个墨迹点`;
            } else {
                fontState.reason = '系统字体渲染不出中文（探针 0 个墨迹点）'
                    + (process.env.MATHJAX_NO_SYS_FONTS === '1' ? '，且 MATHJAX_NO_SYS_FONTS=1 关掉了系统字体' : '')
                    + (fontState.fileReason ? `；显式字体也不可用：${fontState.fileReason}` : '');
            }
        }
    } catch (err) {
        fontState.reason = `确定中文字体时异常：${err.message}`;
    }
    finishFont();
    return fontState;
}

function finishFont() {
    if (fontState.status === 'file') {
        console.log(`中文字体：使用指定字体文件。family="${fontState.family}" 路径=${fontState.path}`
            + `${fontState.cached ? '（复用上次落盘出的副本）' : '（本次写入）'}`
            + `，来源 ${fontState.source}，${fontState.verdict}`);
    } else if (fontState.status === 'system') {
        console.log(`中文字体：使用系统字体（缺省族 "${fontState.family}"，设备自带 Noto Sans SC / HYQiHei），${fontState.verdict}`);
    } else {
        console.warn(`警告：中文字体不可用，公式里的中文会显示为空白。原因：${fontState.reason}`);
        console.warn(`  可用 MATHJAX_FONT=<字体文件路径> 指定字体，或把字体文件放到 /userdata/PenMods、`
            + `/userdisk/PenMods（文件名 ${CJK_FONT_FILE}）后重试。`);
    }
}

// 默认（系统字体）的 resvg 字体选项。设备自带 Noto Sans SC / HYQiHei，resvg 经 fontdb 的
// fontconfig 支持自己找到它们；MATHJAX_NO_SYS_FONTS=1 是关掉系统字体的逃生开关
// （此时只有显式指定的字体文件能用，中文多半会空白）。
function systemFontOptions() {
    return {
        fontFiles: [],
        loadSystemFonts: process.env.MATHJAX_NO_SYS_FONTS !== '1',
        defaultFontFamily: SYSTEM_FONT_FAMILY
    };
}

// resvg 的字体选项。
// 注意：resvg-js 2.6.2 会把 serifFamily / sansSerifFamily / cursiveFamily / fantasyFamily /
// monospaceFamily 解析进结构体，但渲染时从不读它们，只有 fontFiles / loadSystemFonts /
// defaultFontFamily 起作用，所以这里不再传那五个字段。
function resvgFontOptions() {
    // 显式指定了字体文件：只喂这一份，设备上有哪些系统字体不再影响结果
    if (fontState.status === 'file') {
        return {
            fontFiles: [fontState.path],
            loadSystemFonts: false,
            defaultFontFamily: fontState.family
        };
    }
    // 默认路径：系统字体
    return systemFontOptions();
}

// /health 与 /render 里如实报告字体状态
function cjkReport() {
    const available = fontState.status === 'file' || fontState.status === 'system';
    return {
        cjkFont: available,
        // 只有显式字体文件才有路径；系统字体模式没有单一路径
        cjkFontPath: fontState.status === 'file' ? fontState.path : null,
        cjkFontFamily: fontState.family,
        cjkFontSource: fontState.status === 'file' ? 'file'
            : (fontState.status === 'system' ? 'system' : 'none'),
        cjkFontError: available ? null : fontState.reason
    };
}

// --- 简单的异步互斥锁 ---
class Mutex {
    constructor() { this._queue = []; this._locked = false; }
    async acquire() {
        if (!this._locked) { this._locked = true; return; }
        return new Promise(resolve => this._queue.push(resolve));
    }
    release() {
        if (this._queue.length > 0) { this._queue.shift()(); }
        else { this._locked = false; }
    }
}

// --- 简单的每 IP 限速器 ---
class RateLimiter {
    constructor(windowMs = 1000, maxRequests = 10) {
        this.windowMs = windowMs;
        this.maxRequests = maxRequests;
        this.hits = new Map();
        setInterval(() => this._cleanup(), windowMs * 2).unref();
    }
    _cleanup() {
        const now = Date.now();
        for (const [ip, timestamps] of this.hits) {
            const fresh = timestamps.filter(t => now - t < this.windowMs);
            if (fresh.length === 0) this.hits.delete(ip);
            else this.hits.set(ip, fresh);
        }
    }
    allow(ip) {
        const now = Date.now();
        const timestamps = (this.hits.get(ip) || []).filter(t => now - t < this.windowMs);
        if (timestamps.length >= this.maxRequests) return false;
        timestamps.push(now);
        this.hits.set(ip, timestamps);
        return true;
    }
}

const rateLimiter = new RateLimiter(1000, RATE_LIMIT_PER_SECOND);

// --- MathJax 转换并发（worker 线程） ---
// 设备只有 4 个 A35 核：默认 2 个转换 worker 与 resvg 光栅化并行，留出余量给界面线程
// （服务端整体还降了 nice，见 main()）。1 个 worker 只是把转换挪出主线程、没有并行收益；
// 4 个以上只会互相抢核并多占内存（每个 worker 一份 MathJax，实测约 +22MB）。
// TEX_WORKERS=0 关闭线程池，退回原来的进程内主线程渲染。
const texWorkersEnv = parseInt(process.env.TEX_WORKERS === undefined ? '2' : process.env.TEX_WORKERS, 10);
const TEX_WORKERS = isNaN(texWorkersEnv) ? 2 : Math.max(0, Math.min(4, texWorkersEnv));

// --- 光栅化并发 ---
// 每次 new Resvg() 都会新建一个 fontdb 并 load_system_fonts()（解析 fonts.conf + 扫描
// /usr/lib/fonts 里的 100+ 个字体），这是单次渲染里最贵的一段，而且完全同步。
// resvg-js 的 renderAsync() 把「建 Resvg + 渲染」整套丢给 napi 的 worker 线程池
// （libuv 默认 4 线程），所以并发几个请求是**真并行**，不是在一个 JS 线程上排队。
// 以前整个 /render 被 renderMutex 串行化，客户端那 4 个并发请求实际只能一个接一个地渲染。
// 这里改成只给"光栅化"这一步设上限，MathJax 转换仍在主线程（很快且做过去重）。
// 上限默认 3：设备只有 4 个 A35 核、内存也紧，留一个核给主线程和 UI 服务。
const RENDER_CONCURRENCY = Math.max(1, Math.min(4, parseInt(process.env.RENDER_CONCURRENCY || '', 10) || 3));
class Semaphore {
    constructor(count) { this._free = count; this._waiters = []; }
    acquire() {
        if (this._free > 0) {
            this._free--;
            return Promise.resolve();
        }
        return new Promise(resolve => this._waiters.push(resolve));
    }
    release() {
        const next = this._waiters.shift();
        if (next) next();
        else this._free++;
    }
}
const renderSemaphore = new Semaphore(RENDER_CONCURRENCY);
const inFlightRenders = new Map();

/// 在该请求的 worker 线程上把一张 SVG 光栅化成 PNG。返回 null 表示并发已满、调用方应改用同步路径。
async function rasterizeAsync(svgText, options) {
    const image = await renderAsync(svgText, options);
    return image;
}

// --- 渲染结果 LRU 缓存（按请求输入） ---
// 客户端每个进程维护自己的公式缓存，但应用重启、或另一条会话重新打开时，同一段回答里的
// 公式会原样再请求一遍。这里按"影响输出的全部输入"缓存响应体，命中时直接回上次的响应，
// 省掉一次 MathJax 转换和一次 resvg 光栅化 —— 后者最贵：resvg-js 2.6.2 的每个 Resvg 实例
// 都要重新装载系统字体（实测 x86 上 loadSystemFonts:true 约 13ms，同一张图关掉后 0.2ms），
// 设备上的字体文件更多、更慢。
//
// 键必须覆盖所有影响输出的输入：latex、display、屏幕宽高（决定 maxW 与 containerWidth）、
// 颜色，以及字体状态（启动探测定下来之后就固定了，仍然放进键里，免得 pending 期间算出的
// 结果在字体状态切换后被复用）。输出尺寸规则与 RENDERER_VERSION 都不受影响。
const RENDER_CACHE_MAX = 160;      // 160 条响应；实测单条 1.2–24 KB，满盘约 1.5–3 MB
const renderCache = new Map();     // Map 保持插入顺序：重插即"最近使用"，头部即最久未用
function renderCacheKey(latex, display, sw, sh, color) {
    return [latex, display ? 1 : 0, sw, sh, color, fontState.status, fontState.family || ''].join('\u0001');
}
function renderCacheGet(key) {
    const hit = renderCache.get(key);
    if (hit === undefined) return null;
    renderCache.delete(key);
    renderCache.set(key, hit);
    return hit;
}
function renderCachePut(key, value) {
    renderCache.set(key, value);
    while (renderCache.size > RENDER_CACHE_MAX) {
        renderCache.delete(renderCache.keys().next().value);
    }
    return value;
}

/**
 * 根据 SVG 原始尺寸计算最优的 Resvg fitTo 尺寸。
 *
 * 策略：一律按 REF_EM 下的自然尺寸出图，只做缩小，不做放大：
 *   MAX_WIDTH  — 宽度不超出气泡可用宽
 *   MAX_HEIGHT — 高度不超出屏幕
 *
 * 一律按 REF_EM 基准字号出图，只缩不放：把过小的公式"放大到可读尺寸"会让同一段回答里
 * 单个字符的公式（自然尺寸很小）与长公式（已被宽度上限压过）字号相差数倍。
 */
function calcFitTo(svgStr, screenW, screenH) {
    const size = getSvgExSize(svgStr);
    const maxW = Math.min(Math.round(screenW) - 20, MAX_RENDER_WIDTH);
    if (!size) return { mode: 'width', value: Math.max(maxW, MIN_PNG_DIM) };

    // 下面的高度上限目前在真实请求里不会生效：rasterize 只在拿不到尺寸（size 为空或宽 0）时
    // 才调用 calcFitTo，那种 SVG 的 ex 尺寸同样为空（或高宽都是 0），所以上面那句就返回了；
    // 真正的公式一律走 rasterize 的"按宽度"分支。实测 \begin{pmatrix}a\\…\\h\end{pmatrix}
    // 会原样返回 42x195（> 一屏 170、更 > 60% 的 102），这是有意的：只缩宽度能保住统一基准字号，
    // 长式子竖排后本来就允许超过一屏、由客户端滚动。留着这段是为了万一将来有别的调用方。
    const MAX_H = Math.round(screenH * 0.6);

    // 概念字号 REF_EM 下的自然像素尺寸
    // MathJax 默认 ex = em/2，因此 1ex = REF_EM/2 px
    const natW = size.w_ex * REF_EM / 2;
    const natH = size.h_ex * REF_EM / 2;

    const scale = Math.min(1, maxW / natW, MAX_H / natH);

    const finalW = Math.max(1, Math.round(natW * scale));
    return { mode: 'width', value: finalW };
}

// worker 线程没法从 pkg 的只读快照里直接加载脚本：把打包进来的 worker.bundle.js 释放到临时目录
// 再启动（已存在且大小一致就复用）。普通 node 环境直接跑源码 worker.js（require('./tex-engine')），
// 开发时不需要先构建。返回 null 表示没有可用的 worker 脚本，由调用方回退进程内渲染。
function prepareWorkerScript() {
    if (!process.pkg) {
        const dev = path.join(__dirname, 'worker.js');
        return fs.existsSync(dev) ? dev : null;
    }
    try {
        const data = fs.readFileSync(path.join(__dirname, 'worker.bundle.js'));
        const hash = crypto.createHash('sha1').update(data).digest('hex').slice(0, 12);
        const target = path.join(os.tmpdir(), `mathjax-tex-worker-${hash}.js`);
        try {
            if (fs.statSync(target).size === data.length) return target;
        } catch (err) { /* 还没释放过，往下写 */ }
        const tmp = `${target}.${process.pid}.tmp`;
        fs.writeFileSync(tmp, data);
        if (fs.statSync(tmp).size !== data.length) throw new Error('释放不完整');
        fs.renameSync(tmp, target);
        return target;
    } catch (err) {
        console.warn(`警告：无法准备 MathJax worker 脚本（${err.message}）`);
        return null;
    }
}

async function main() {
    let port = 3000;
    const portArgIndex = process.argv.indexOf('--port');
    if (portArgIndex > -1 && process.argv[portArgIndex + 1]) {
        const parsedPort = parseInt(process.argv[portArgIndex + 1], 10);
        if (!isNaN(parsedPort) && parsedPort > 0) port = parsedPort;
    }

    // 中文字体在启动时就定下来并验证（不是等第一个请求）：日志里能看到最终用的是系统字体还是
    // 指定字体文件（含路径与 family），/health 一上来就能如实报告；失败也只是没有中文，服务照常。
    const cjk = ensureCjkFont();
    const cjkFamily = cjk.status === 'file' ? cjk.family : null;

    // MathJax 转换默认放在 worker 线程池里：主进程不加载 MathJax，事件循环不再被同步转换阻塞。
    // TEX_WORKERS=0 退回原来的进程内主线程渲染（应急开关）；worker 起不来或连续崩溃会自动回退。
    let texPool = null;
    let localEngine = null;
    const getLocalEngine = () => {
        if (!localEngine) {
            log('正在初始化进程内 MathJax（兜底路径）…');
            localEngine = createTexEngine({ cjkFamily: cjkFamily });
            log('MathJax 初始化完成');
        }
        return localEngine;
    };
    const computeWrapped = (request) => {
        if (texPool && !texPool.unavailable()) {
            return texPool.render(request).then((res) => {
                // Once worker pool serves requests cleanly again, drop fallback heap.
                if (localEngine && texPool.readyCount() > 0) {
                    localEngine = null;
                }
                return res;
            }).catch((err) => {
                if (err.texError) throw err;
                log(`MathJax worker 渲染失败，回退主线程：${err.message}`);
                return getLocalEngine().wrap(request);
            });
        }
        return Promise.resolve().then(() => getLocalEngine().wrap(request));
    };
    if (TEX_WORKERS > 0) {
        const workerScript = prepareWorkerScript();
        if (workerScript) {
            texPool = new TexPool({
                size: TEX_WORKERS,
                workerScript: workerScript,
                workerData: { cjkFamily: cjkFamily },
                log: log
            });
            server.texPool = texPool;
            texPool.start();
            log(`MathJax 转换线程池：${TEX_WORKERS} 个 worker 线程`);
        } else {
            console.warn('警告：MathJax worker 脚本不可用，回退到进程内渲染');
            getLocalEngine();
        }
    } else {
        log('MathJax 转换线程池已关闭（TEX_WORKERS=0），使用进程内主线程渲染');
        getLocalEngine();
    }

    const app = express();
    app.use(express.json({ limit: '64kb' }));

    app.get('/health', (_req, res) => {
        // 幂等：选择/探针验证只做一次，这里只是把状态读出来
        ensureCjkFont();
        res.json({
            status: 'ok',
            uptime: process.uptime(),
            renderer: RENDERER_VERSION,
            // 并行渲染能力（1 = 串行）。新客户端据此决定发送节奏：
            // 老服务端没有这个字段，客户端保持保守的约 8 请求/秒。
            parallel: renderAsync ? RENDER_CONCURRENCY : 1,
            // 已就绪的 MathJax 转换 worker 数（0 = 走进程内主线程渲染）
            texWorkers: texPool ? texPool.readyCount() : 0,
            ...cjkReport()
        });
    });

    app.post('/render', async (req, res) => {
        const clientIp = req.ip || req.connection.remoteAddress || 'unknown';

        if (!rateLimiter.allow(clientIp)) {
            res.set('Retry-After', '1');
            return res.status(429).json({ error: '请求过于频繁，请稍后再试' });
        }

        const body = (req.body && typeof req.body === 'object') ? req.body : {};
        const {
            latex,
            display = true,
            screenWidth = SCREEN_WIDTH,
            screenHeight = SCREEN_HEIGHT
        } = body;
        const rawColor = typeof body.color === 'string' ? body.color.trim() : '#FFFFFF';
        const color = /^#[0-9a-fA-F]{3,8}$/.test(rawColor) ? rawColor : '#FFFFFF';

        if (!latex || typeof latex !== 'string') {
            return res.status(400).json({ error: "缺少必需字段：'latex'" });
        }

        if (latex.length > MAX_LATEX_LENGTH) {
            return res.status(400).json({
                error: `LaTeX 内容过长，最大允许 ${MAX_LATEX_LENGTH} 字符`
            });
        }

        const numW = Number(screenWidth);
        const numH = Number(screenHeight);
        const sw = Math.max(Math.round(Number.isFinite(numW) ? numW : SCREEN_WIDTH), MIN_PNG_DIM);
        const sh = Math.max(Math.round(Number.isFinite(numH) ? numH : SCREEN_HEIGHT), MIN_PNG_DIM);

        // 完全相同的一次渲染（同式子/同宽度/同颜色/同字体状态）直接复用上次的响应体。
        const cacheKey = renderCacheKey(latex, display, sw, sh, color);
        const cachedResponse = renderCacheGet(cacheKey);
        if (cachedResponse) {
            log(`缓存命中：latex="${latex.slice(0, 30)}" (${clientIp})`);
            return res.status(200).json(cachedResponse);
        }

        try {
            let pending = inFlightRenders.get(cacheKey);
            if (!pending) {
                const maxW = Math.min(sw - 20, MAX_RENDER_WIDTH);
                const rasterize = async (svg, size) => {
                    const fitTo = size && size.w > 0
                        ? { mode: 'width', value: Math.max(1, Math.round(Math.min(size.w, maxW))) }
                        : calcFitTo(svg, sw, sh);
                    const needsFonts = svg.includes('<text');
                    const options = {
                        fitTo,
                        font: needsFonts ? resvgFontOptions() : { fontFiles: [], loadSystemFonts: false }
                    };
                    let pngData;
                    if (renderAsync) {
                        await renderSemaphore.acquire();
                        try {
                            pngData = await renderAsync(svg, options);
                        } finally {
                            renderSemaphore.release();
                        }
                    } else {
                        pngData = new Resvg(svg, options).render();
                    }
                    return {
                        data: pngData.asPng().toString('base64'),
                        width: pngData.width,
                        height: pngData.height
                    };
                };

                pending = (async () => {
                    const wrapped = await computeWrapped({
                        latex: latex,
                        display: display,
                        sw: sw,
                        maxW: maxW,
                        maxLines: MAX_WRAP_LINES,
                        color: color
                    });
                    const naturalWidth = wrapped.size ? Math.round(wrapped.size.w) : null;
                    const naturalHeight = wrapped.size ? Math.round(wrapped.size.h) : null;

                    const cjkFields = {
                        cjkFont: fontState.status === 'file' || fontState.status === 'system',
                        cjkFontFamily: fontState.family
                    };

                    if (!wrapped.lines) {
                        const png = await rasterize(wrapped.single, wrapped.size);
                        log(`渲染：${png.width}×${png.height}  latex="${latex.slice(0, 30)}" (${clientIp})`);
                        return renderCachePut(cacheKey, {
                            data: png.data,
                            width: png.width,
                            height: png.height,
                            naturalWidth,
                            naturalHeight,
                            renderer: RENDERER_VERSION,
                            parallel: renderAsync ? RENDER_CONCURRENCY : 1,
                            ...cjkFields
                        });
                    }

                    const lines = [];
                    for (const line of wrapped.lines) {
                        const png = await rasterize(line.svg, line.size);
                        lines.push({
                            data: png.data,
                            width: png.width,
                            height: png.height,
                            naturalWidth: line.size ? Math.round(line.size.w) : null,
                            latex: line.latex
                        });
                    }
                    const width = lines.reduce((max, line) => Math.max(max, line.width), 0);
                    const height = lines.reduce((sum, line) => sum + line.height, 0) + (lines.length - 1) * LINE_GAP;
                    log(`换行渲染：${lines.length} 行 ${width}×${height}  latex="${latex.slice(0, 30)}" (${clientIp})`);
                    return renderCachePut(cacheKey, {
                        data: lines[0].data,
                        width,
                        height,
                        lines,
                        gap: LINE_GAP,
                        naturalWidth,
                        naturalHeight,
                        renderer: RENDERER_VERSION,
                        parallel: renderAsync ? RENDER_CONCURRENCY : 1,
                        ...cjkFields
                    });
                })();
                inFlightRenders.set(cacheKey, pending);
                pending.finally(() => {
                    if (inFlightRenders.get(cacheKey) === pending) inFlightRenders.delete(cacheKey);
                });
            }
            const payload = await pending;
            return res.status(200).json(payload);
        } catch (error) {
            console.error(`渲染失败 (${clientIp})：`, error.message);
            res.status(500).json({ error: '渲染失败', details: error.message });
        }
    });

    server.instance = app.listen(port, '127.0.0.1', () => {
        console.log(`MathJax 服务已启动：http://127.0.0.1:${port}`);
        console.log(`  屏幕尺寸: ${SCREEN_WIDTH}×${SCREEN_HEIGHT}`);
        // 高度不设上限：长式子竖排后本就该超过一屏，由客户端滚动查看；只有宽度受 MAX_RENDER_WIDTH 限制。
        // calcFitTo 的高度分支只在拿不到 ex 尺寸的兜底路径里生效。
        console.log(`  尺寸策略: 统一基准字号，只缩不放 [宽 ≤ ${MAX_RENDER_WIDTH}px；高度不设上限，超出的由客户端滚动]`);
        console.log(`  长公式处理: 顶层运算符/箭头处换行（最多 ${MAX_WRAP_LINES} 行），行间距 ${LINE_GAP}px`);
        console.log(`  中文字体: ${cjk.status === 'file'
            ? `指定字体 family="${cjk.family}" dir=${cjk.dir} (${cjk.verdict})`
            : (cjk.status === 'system'
                ? `系统字体 family="${cjk.family}" (${cjk.verdict})`
                : `不可用（${cjk.reason}），中文会显示为空白`)}`);
        console.log(`  并发渲染: ${renderAsync ? `${RENDER_CONCURRENCY} 路并行 (worker 线程)` : '串行（binding 无 renderAsync）'}`);
        console.log(`  MathJax 转换: ${texPool ? `${TEX_WORKERS} 个 worker 线程并行（主进程不加载 MathJax）` : '进程内主线程串行（TEX_WORKERS=0 或 worker 不可用）'}`);
        console.log(`  进程优先级: ${nicenessApplied ? `nice +${nicenessApplied}（低于界面进程）` : '默认（nice 0）'}`);
        console.log(`  频率限制: ${RATE_LIMIT_PER_SECOND} req/s per IP`);
        console.log(`  调试日志: ${DEBUG ? '开启' : '关闭'} (设置 DEBUG=1 开启)`);
    });
    server.port = port;
}

function shutdown(signal) {
    console.log(`\n收到 ${signal}，正在关闭…`);
    if (server.texPool) {
        server.texPool.close();
        server.texPool = null;
    }
    if (server.instance) {
        server.instance.close(() => {
            console.log('服务器已关闭');
            process.exit(0);
        });
        setTimeout(() => {
            console.error('强制退出');
            process.exit(1);
        }, 5000).unref();
    } else {
        process.exit(0);
    }
}

process.on('SIGTERM', () => shutdown('SIGTERM'));
process.on('SIGINT', () => shutdown('SIGINT'));

main().catch(err => {
    console.error('服务器启动失败：', err);
    process.exit(1);
});
