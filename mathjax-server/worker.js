'use strict';

// MathJax 转换 worker：持有自己的 MathJax 引擎，同步执行一条公式的换行与尺寸计算，
// 把 SVG 字符串与尺寸回传主线程；真正光栅化成 PNG 仍在主线程的 resvg 异步池里做。
// 这样 MathJax 转换不再阻塞主线程的事件循环，多条公式可以分到不同核心上并行。
const { parentPort, workerData } = require('worker_threads');
const { createTexEngine } = require('./tex-engine.js');

const data = workerData || {};
const engine = createTexEngine({ cjkFamily: data.cjkFamily || null });

// 先跑两条预热公式，触发 MathJax 的宏包/字体路径初始化与 V8 JIT：
// 否则第一条真实回答的整批公式会落在冷代码上，实测 12 条冷公式比原来的主线程版本还慢
// （1.87s vs 1.2s），预热后稳定在约 1.0s。预热失败不影响后续请求。
try {
    const previewRequest = (latex) => ({ latex: latex, display: true, sw: 320, maxW: 300, maxLines: 8, color: '#FFFFFF' });
    engine.wrap(previewRequest('E=mc^2+\\frac{1}{2}'));
    engine.wrap(previewRequest('\\text{中文}=60\\%'));
} catch (err) { /* 预热失败忽略 */ }

parentPort.on('message', (msg) => {
    if (!msg || typeof msg !== 'object') return;
    try {
        const wrapped = engine.wrap(msg.request);
        parentPort.postMessage({ type: 'result', id: msg.id, wrapped: wrapped });
    } catch (err) {
        parentPort.postMessage({ type: 'error', id: msg.id, message: String((err && err.message) || err) });
    }
});

parentPort.postMessage({ type: 'ready' });
