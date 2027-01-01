'use strict';

// MathJax 转换引擎：LaTeX -> SVG 字符串 + 尺寸度量 + 长公式换行。
// 纯计算，不依赖 HTTP / resvg / 字体探测结果（显式指定字体只通过 cjkFamily 体现）。
// 主进程（TEX_WORKERS=0 或 worker 不可用时的兜底）与 worker 线程（默认路径）共用这个模块。
// MathJax 只在 createTexEngine() 里 require：主进程启用 worker 池时不加载 MathJax，省下约 20MB 内存。

const MIN_PNG_DIM = 16;
const REF_EM = 16;        // 用于自然尺寸计算的概念字号
const SCRIPT_SCALE = '0.55';     // 上标/下标尺寸缩放倍数（默认 0.707）
const SVG_EX_RE = /(?:width|height)="([0-9.]+)ex"/g;

// XML/SVG 属性里不能出现裸引号
function xmlAttr(value) {
    return String(value).replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/</g, '&lt;');
}

/**
 * 只把 <text> 元素的 font-family 换成中文字体。
 * MathJax 的数学符号全是 <path>，<text> 只用于"它自己字体里没有的字"，也就是中文这类回退字形，
 * 所以改这里既能让中文出来，又不会动到算式本身的排版（各元素的 translate 由 MathJax 固定给出）。
 */
function applyCjkFamily(svg, family) {
    const attr = xmlAttr(family);
    return svg.replace(/<text\b[^>]*>/g, (tag) => {
        if (/font-family\s*=\s*"[^"]*"/.test(tag)) return tag.replace(/font-family\s*=\s*"[^"]*"/, `font-family="${attr}"`);
        return tag.replace(/^<text\b/, `<text font-family="${attr}"`);
    });
}

/**
 * 解析 SVG 中以 ex 为单位的原始宽高。
 * MathJax 输出：<svg width="1.294ex" height="1.025ex" viewBox="...">
 */
function getSvgExSize(svgStr) {
    SVG_EX_RE.lastIndex = 0;
    const wm = SVG_EX_RE.exec(svgStr);
    const hm = SVG_EX_RE.exec(svgStr);
    if (!wm || !hm) return null;
    return { w_ex: parseFloat(wm[1]), h_ex: parseFloat(hm[1]) };
}

// -----------------------------------------------------------------------
// 长公式换行
//
// 一条式子放不下时不再整体压小（压小后字号只有别的公式的几分之一），而是在顶层
// 运算符处断成多行，每行都按同一个基准字号出图，由客户端竖排显示。断点只取顶层
// 的运算符：括号内、\left…\right 内、\begin…\end 环境内都不拆。
//
// 断点类别：
//   关系符（=、\le、\implies…）→ 箭头（\xrightarrow、\to、\Rightarrow…，断在箭头之前）
//   → 加减 → 乘除 → \text{} 内的中文标点/空白 → 顶层中文标点 → \quad/\qquad 与 "\ "
// 优先级数值见下面两张表；行数超过上限时按优先级从弱到强合并相邻行。
// -----------------------------------------------------------------------

// 断点在"宏之前"的命令。优先级越小越优先，行数超过上限时按优先级从弱到强合并相邻行，
// 所以关系符最不容易被合并掉，间距类最先被合并。
const BREAK_BEFORE_COMMANDS = {
    // 0 关系符
    '\\approx': 0, '\\equiv': 0, '\\neq': 0, '\\ne': 0, '\\sim': 0, '\\simeq': 0, '\\cong': 0,
    '\\le': 0, '\\leq': 0, '\\ge': 0, '\\geq': 0, '\\ll': 0, '\\gg': 0, '\\propto': 0,
    '\\implies': 0, '\\iff': 0, '\\therefore': 0, '\\because': 0, '\\in': 0, '\\notin': 0,
    '\\subset': 0, '\\subseteq': 0, '\\supset': 0, '\\supseteq': 0,
    // 1 箭头类：断在箭头之前，箭头落在下一行行首。反应式、推导链靠箭头连接，通常最长，
    //   优先级排在关系符之后、加减之前。
    '\\xrightarrow': 1, '\\xleftarrow': 1, '\\xleftrightarrow': 1, '\\xRightarrow': 1, '\\xLeftarrow': 1,
    '\\longrightarrow': 1, '\\longleftarrow': 1, '\\longleftrightarrow': 1,
    '\\Longrightarrow': 1, '\\Longleftarrow': 1, '\\Longleftrightarrow': 1,
    '\\rightarrow': 1, '\\leftarrow': 1, '\\leftrightarrow': 1,
    '\\Rightarrow': 1, '\\Leftarrow': 1, '\\Leftrightarrow': 1,
    '\\to': 1, '\\gets': 1, '\\mapsto': 1, '\\longmapsto': 1,
    '\\hookrightarrow': 1, '\\hookleftarrow': 1, '\\rightleftharpoons': 1, '\\leftharpoonup': 1,
    // 2 加减
    '\\pm': 2, '\\mp': 2,
    // 3 乘除
    '\\times': 3, '\\cdot': 3, '\\div': 3, '\\cup': 3, '\\cap': 3, '\\ast': 3
};

// "宏之后"可以断的间距类命令（断在它们之后，免得下一行以空格开头）
const BREAK_AFTER_COMMANDS = { '\\quad': 6, '\\qquad': 6 };

// 这些宏的参数是"文本"，里面的中文标点/空格也可以断行（把宏拆成两段重新闭合）。
// 嵌套时（\text{…\textbf{…}}）断开位置两侧会按顺序补全所有打开的文本宏，见 splitAtPoints。
const TEXT_MACROS = [
    '\\text', '\\textrm', '\\textnormal', '\\textbf', '\\textit', '\\textsf', '\\texttt',
    '\\textmd', '\\textup', '\\emph', '\\mathrm', '\\mathbf', '\\mathit', '\\mathsf', '\\mathtt',
    '\\mbox', '\\operatorname'
];
// \text{} 内部：中文标点、ASCII 标点、空白之后都能断
const CJK_BREAK_AFTER = /[，。；、：！？,;:\s]/;
// 公式顶层（宏外）直接写中文标点时也能断
const TOP_CJK_BREAK_AFTER = /[，。；、：！？]/;

function readCommand(latex, start) {
    let i = start + 1;
    let name = '';
    if (i < latex.length && /[a-zA-Z]/.test(latex[i])) {
        while (i < latex.length && /[a-zA-Z]/.test(latex[i])) name += latex[i++];
    } else {
        name = latex[i] || '';
        i++;
    }
    return { name, end: i };
}

/**
 * 扫描可换行位置。返回 [{index, reopen, priority}]：
 *   index    —— 在该下标处切分
 *   reopen   —— 非空时表示这里把 \text{…} 切开了，后一段要补回 "\text{"
 *   priority —— 越小越优先
 *
 * 断点分三类：
 *   A. 顶层运算符/箭头/间距命令：只在整个式子的最外层（depth===0 && 不在 \left…\right 里、
 *      不在 \begin…\end 里）才产生，绝不切开括号、\left…\right、环境；
 *   B. \text{} 等文本宏内部的中文标点与空白：允许切，且切完会补回闭合（见 splitAtPoints）。
 *      但要求此刻所有打开的花括号都属于文本宏本身（plainOpen===0）——否则切点会落在
 *      "\xrightarrow{…}" 这类外层分组的中间，切出来的两段各自都不完整；
 *   C. 公式顶层直接写的中文标点（，；、 等）：在它之后断。
 */
function scanBreakPoints(latex) {
    const points = [];
    let depth = 0;          // 花括号深度
    let plainOpen = 0;      // 其中"不属于文本宏"的打开花括号数
    let leftRight = 0;
    let envDepth = 0;
    const braceIsText = [];  // 每个 { 是否属于文本宏
    const textStack = [];    // 当前打开的文本宏（最内层在栈顶）
    let pendingText = null;

    for (let i = 0; i < latex.length;) {
        const ch = latex[i];

        if (ch === '\\') {
            const { name, end } = readCommand(latex, i);

            if (name === 'begin') { envDepth++; i = end; continue; }
            if (name === 'end') { envDepth = Math.max(0, envDepth - 1); i = end; continue; }
            if (name === 'left') { leftRight++; i = end; continue; }
            if (name === 'right') { leftRight = Math.max(0, leftRight - 1); i = end; continue; }

            if (TEXT_MACROS.indexOf('\\' + name) >= 0) {
                pendingText = '\\' + name;
                i = end;
                continue;
            }

            const top = depth === 0 && leftRight === 0 && envDepth === 0;
            if (top && BREAK_BEFORE_COMMANDS['\\' + name] !== undefined) {
                // 断在命令之前：箭头落在下一行行首，读起来像"下一步"
                points.push({ index: i, reopen: '', priority: BREAK_BEFORE_COMMANDS['\\' + name] });
            } else if (top && BREAK_AFTER_COMMANDS['\\' + name] !== undefined) {
                points.push({ index: end, reopen: '', priority: BREAK_AFTER_COMMANDS['\\' + name] });
            } else if (top && name === ' ') {
                // 转义空格 "\ "：断在它之后（它本身是"空格"，断在之前会把这行末尾的空格甩到下一行行首）
                points.push({ index: end, reopen: '', priority: 6 });
            }
            i = end;
            continue;
        }

        if (ch === '{') {
            depth++;
            // 只有"紧跟文本宏的 {"算文本宏的花括号；文本宏里面的裸 {…}、^{…} 之类一律算普通分组，
            // 那样它们中间就不允许断开（断开要跨过它们，两边都得补括号，得不偿失）
            const isText = pendingText !== null;
            braceIsText.push(isText);
            if (!isText) plainOpen++;
            if (pendingText) {
                textStack.push({ macro: pendingText, depth: depth });
                pendingText = null;
            }
            i++;
            continue;
        }
        if (ch === '}') {
            if (textStack.length > 0 && textStack[textStack.length - 1].depth === depth)
                textStack.pop();
            if (braceIsText.pop() === false) plainOpen = Math.max(0, plainOpen - 1);
            depth = Math.max(0, depth - 1);
            i++;
            continue;
        }

        // B. 文本宏内部：中文/ASCII 标点或空格之后可以断行，后一段会补回宏名重新闭合。
        //    plainOpen===0 保证切点处打开的花括号全部是文本宏自己的：
        //    断开时"全部关掉、下一段按原顺序全部重开"（见 splitAtPoints），两边都是完整 LaTeX。
        if (textStack.length > 0 && plainOpen === 0 && leftRight === 0 && envDepth === 0
                && CJK_BREAK_AFTER.test(ch) && i + 1 < latex.length && latex[i + 1] !== '}') {
            // 最后一个条件：标点正好是 \text{…} 的最后一个字符时不切，否则会多出一段空的 \text{}
            // reopen 用数组：\text{…\textbf{…}} 这种嵌套时要把两层宏都重开
            points.push({
                index: i + 1,
                reopen: textStack.map((item) => item.macro),
                priority: 4
            });
        }

        // C. 顶层（宏外）的全角标点之后
        if (depth === 0 && leftRight === 0 && envDepth === 0
                && TOP_CJK_BREAK_AFTER.test(ch) && i + 1 < latex.length) {
            points.push({ index: i + 1, reopen: '', priority: 5 });
        }

        if (depth === 0 && leftRight === 0 && envDepth === 0
                && (ch === '=' || ch === '+' || ch === '-' || ch === ',' || ch === ';')) {
            let p = i - 1;
            while (p >= 0 && /\s/.test(latex[p])) p--;
            const prev = p >= 0 ? latex[p] : '';
            // 一元 +/- 只在"左操作数还没出现"时成立：行首、运算符、开启类括号。
            // 闭括号 }、)、] 不属于开启类 —— 它们后面的 +/- 一定是二元运算符；把它们算进去会让
            // \frac{a}{b}+\frac{c}{d}、x_{1}+x_{2}、f(x)+g(y)、\text{A}+\text{B} 这类式子一个断点都没有。
            const unary = (ch === '+' || ch === '-')
                && (prev === '' || prev === '\\' || '=+-*/<>([{,;:'.includes(prev));
            if (!unary) {
                const priority = ch === '=' ? 0 : (ch === ',' || ch === ';' ? 5 : 2);
                points.push({ index: i, reopen: '', priority });
            }
        }
        i++;
    }

    return points;
}

// 在给定断点处切分。切点落在文本宏内部时（cut.reopen 是当时打开的文本宏名数组，
// 由外到内），前一段按个数补上右花括号、后一段按同样顺序重开这些宏，
// 保证每一段自己都是完整的 LaTeX（嵌套的 \text{…\textbf{…}} 也不会漏括号）。
function splitAtPoints(latex, points) {
    const cuts = points
        .filter((point) => point.index > 0 && point.index < latex.length)
        .sort((a, b) => a.index - b.index);
    if (cuts.length === 0) return [latex];

    const macroList = (reopen) => {
        if (Array.isArray(reopen)) return reopen;
        return reopen ? [reopen] : [];   // 兼容旧的单个宏名字符串
    };

    const parts = [];
    let start = 0;
    for (const cut of cuts) {
        let piece = latex.slice(start, cut.index);
        const macros = macroList(cut.reopen);
        for (let i = 0; i < macros.length; i++) piece += '}';
        parts.push(piece);
        start = cut.index;
    }
    parts.push(latex.slice(start));

    for (let i = 1; i < parts.length; i++) {
        const macros = macroList(cuts[i - 1].reopen);
        if (macros.length > 0) parts[i] = macros.map((macro) => macro + '{').join('') + parts[i];
    }
    return parts;
}

// 取出最外层 \boxed{…} 的三段：前缀、盒内内容、后缀
function splitBoxed(latex) {
    const at = latex.indexOf('\\boxed{');
    if (at < 0) return null;
    const innerStart = at + '\\boxed{'.length;
    let depth = 0;
    for (let i = innerStart - 1; i < latex.length; i++) {
        if (latex[i] === '{') depth++;
        else if (latex[i] === '}') {
            depth--;
            if (depth === 0)
                return { prefix: latex.slice(0, innerStart), inner: latex.slice(innerStart, i), suffix: latex.slice(i) };
        }
    }
    return null;
}



// 找出"最长的、位于顶层的文本宏实参"（\text{…} / \mathrm{…} …），返回切分所需的位置信息。
// 两个条件都是必须的：
//   1. 必须是顶层（花括号深度 0、不在 \left…\right 里）：切开 \frac{\text{…}}{2} 只会得到
//      "\frac{\text{前半" 和 "后半}}{2}" 两段各缺一半括号的废 LaTeX。顶层切开时前后缀各自完整。
//   2. 取最长而不是第一个：\text{结论} + \text{很长的中文…} 这种"短文本打头"的式子，
//      只看第一个 \text{} 会认定"没东西可切"直接放弃（实测 625px 的句子被压成 300x8、4px 高的字）。
function pickTextArg(content) {
    let best = null;
    let depth = 0;
    let leftRight = 0;
    for (let i = 0; i < content.length;) {
        const ch = content[i];
        if (ch === '\\') {
            const { name, end } = readCommand(content, i);
            if (name === 'left') { leftRight++; i = end; continue; }
            if (name === 'right') { leftRight = Math.max(0, leftRight - 1); i = end; continue; }
            if (depth === 0 && leftRight === 0 && content[end] === '{'
                    && TEXT_MACROS.indexOf('\\' + name) >= 0) {
                // 找配对的右花括号；\{ \} \\ 这类两字符转义要跳过，否则 \text{a \{b\} c} 会数错
                let level = 0;
                let close = -1;
                for (let j = end; j < content.length; j++) {
                    const c = content[j];
                    if (c === '\\') { j++; continue; }
                    if (c === '{') level++;
                    else if (c === '}') { level--; if (level === 0) { close = j; break; } }
                }
                if (close > end) {
                    const inner = content.slice(end + 1, close);
                    if (inner.length > 0 && (!best || inner.length > best.text.length)) {
                        best = { macro: '\\' + name, text: inner, start: i, innerEnd: close };
                    }
                    i = close + 1;
                    continue;
                }
            }
            i = end;
            continue;
        }
        if (ch === '{') depth++;
        else if (ch === '}') depth = Math.max(0, depth - 1);
        i++;
    }
    return best;
}

// 按字数硬切一段内容：只切"真正的文本"（最长的顶层文本宏实参），每段各自重新闭合宏。
// 找不到顶层文本宏就原样返回 —— 绝不能把数学式子切碎再包进 \text{}：
//   \alpha\beta… 会被切成 \text{\alph} + \text{a\delta…}（MathJax 报 "only supported in math mode"），
//   x_{1}+x_{2}… 会被切成 \text{x_{1}+x_{2}+x_} + \text{3}... 甚至 \text{}}（括号不配对），
//   而 abcdefgh… 这种"变量连乘"会被当成文本、渲染成直立的 abcdefgh（数学斜体没了）。
// 切完的顺序保持不变：前缀挂到第一段、后缀挂到最后一段，避免出现"一行只有一个箭头"的空行。
function hardSplitText(content, charsPerLine) {
    if (charsPerLine < 2) return [content];

    const arg = pickTextArg(content);
    if (!arg || arg.text.length <= charsPerLine) return [content];

    const before = content.slice(0, arg.start);      // 完整前缀（宏名之前）
    const after = content.slice(arg.innerEnd + 1);   // 配对的 '}' 之后的完整后缀
    const pieces = [];
    for (let i = 0; i < arg.text.length; i += charsPerLine)
        pieces.push(arg.macro + '{' + arg.text.slice(i, i + charsPerLine) + '}');
    pieces[0] = before + pieces[0];
    pieces[pieces.length - 1] = pieces[pieces.length - 1] + after;
    return pieces;
}

// 竖排成左对齐多行。array 的 & 是列分隔符，所以"裸 &"必须转义，否则一段内容会被拆成两列、
// 甚至报 "Extra alignment tab"。但转义不能无脑做：
//   1. \begin{aligned}…\end{aligned} / \begin{array}…\end{array} 里的 & 是人家自己的列分隔符，
//      转义掉就把多列粘成一列 —— 实测 \boxed{\begin{array}{cc}aaaa+bbbb+cccc & 1111\\…\end{array}=…}
//      换行后渲染成 "aaaa + bbbb + cccc&1111"，表格列没了；
//   2. 正则 /(^|[^\\])&/g 会连带吃掉 & 前一个字符，对连续 && 只处理后一个、对 "\\&" 漏转义。
// 所以按字符扫描：跳过 \\、\{ 这类两字符转义与 \命令名，并记录 \begin/\end 的环境深度，
// 只转义环境之外的 &。
function stackLines(pieces) {
    const safe = pieces.map((piece) => {
        let out = '';
        let envDepth = 0;
        for (let i = 0; i < piece.length; i++) {
            const ch = piece[i];
            if (ch === '\\') {
                const next = piece[i + 1] || '';
                if (next !== '' && /[a-zA-Z]/.test(next)) {
                    let name = '';
                    let j = i + 1;
                    while (j < piece.length && /[a-zA-Z]/.test(piece[j])) name += piece[j++];
                    if (name === 'begin') envDepth++;
                    else if (name === 'end') envDepth = Math.max(0, envDepth - 1);
                    out += piece.slice(i, j);
                    i = j - 1;
                } else {
                    out += ch + next;    // \\、\&、\{ …：连同被转义的字符一起原样保留
                    i++;
                }
                continue;
            }
            out += (ch === '&' && envDepth === 0) ? '\\&' : ch;
        }
        return out;
    });
    return '\\begin{array}{l}' + safe.join(' \\\\ ') + '\\end{array}';
}

// 按「字符数 × 自然宽度占比」估计分行容量，贪心装箱。
// cutPriorities[i] 是 parts[i] 与 parts[i+1] 之间那个断点的优先级，用来记下"这一行是在哪一级
// 的断点上换的行"，行数超上限时优先合并弱断点处（见 mergeToBudget）。
function packParts(parts, capacityChars, cutPriorities) {
    const lines = [];
    const separators = [];
    let current = '';
    for (let i = 0; i < parts.length; i++) {
        const part = parts[i];
        if (current !== '' && current.length + part.length > capacityChars) {
            lines.push(current);
            separators.push(cutPriorities && cutPriorities[i - 1] !== undefined ? cutPriorities[i - 1] : 0);
            current = part;
        } else {
            current += part;
        }
    }
    if (current !== '') lines.push(current);
    return { lines: lines, separators: separators };
}

// 行数超上限时，反复合并"最弱"（priority 数值最大）的断点处的相邻两行直到达标：
// 牺牲的是空格、逗号这类弱断点，关系符与箭头这些主干断点保留；合并出的超宽行由单行缩放兜底。
//
// 并列最弱时不能永远挑最左边那个：一行 5 段的式子每段优先级都是 2，老是合并 0/1 会得到
// "一条巨行 + 若干小行"，最后仍然整条不达标（实测 16 行合并成 1 巨型行 + 7 行，掉回整体缩小）。
// 所以并列时挑"合并后宽度最小"的那对（widths 可选，不传就退化成取最左）。
function mergeToBudget(lines, separators, maxLines, widths) {
    let resultLines = lines.slice();
    let resultSeps = separators.slice();
    let resultWidths = widths ? widths.slice() : null;
    while (resultLines.length > maxLines && resultSeps.length > 0) {
        let weakest = 0;
        for (let i = 1; i < resultSeps.length; i++) {
            if (resultSeps[i] > resultSeps[weakest]) { weakest = i; continue; }
            if (resultSeps[i] === resultSeps[weakest] && resultWidths
                    && resultWidths[i] + resultWidths[i + 1] < resultWidths[weakest] + resultWidths[weakest + 1]) {
                weakest = i;
            }
        }
        resultLines[weakest] = resultLines[weakest] + resultLines[weakest + 1];
        resultLines.splice(weakest + 1, 1);
        resultSeps.splice(weakest, 1);
        if (resultWidths) {
            resultWidths[weakest] += resultWidths[weakest + 1];
            resultWidths.splice(weakest + 1, 1);
        }
    }
    return resultLines;
}

/**
 * 把公式按可用宽度断成多行。
 * 返回 { single } 表示不拆（按原尺寸出图），否则返回每一行的 latex 与自然尺寸。
 */
function wrapLatex(latex, display, maxW, maxLines, renderSvg, svgSize) {
    const whole = renderSvg(latex, display);
    const wholeSize = svgSize(whole);
    if (!wholeSize || wholeSize.w <= maxW) return { single: whole, size: wholeSize };

    // 公共工具：把若干段竖排成一个 array 重排后的公式（可在 \boxed 内部）
    const stackCandidate = (boxInfo, lines) => {
        const body = stackLines(lines);
        return boxInfo ? boxInfo.prefix + body + boxInfo.suffix : body;
    };
    const measure = (candidate) => {
        const svg = renderSvg(candidate, display);
        const size = svgSize(svg);
        return { svg: svg, size: size, fits: !!(size && size.w <= maxW) };
    };
    // 把若干段竖排成一块（\boxed 内/外都行），整块仍超宽时只把"超宽的那几行"再切细重排，
    // 最多 rounds 轮。为什么要按整块宽度倒推每行预算：array 自己有列间距、外面套 \boxed 还有框，
    // 整块宽度 = 最宽一行 + 内边距（实测 ~9px）。只保证"每行 ≤ maxW"是不够的 —— 每行刚好
    // 299px 时整块会到 ~308px、过不了 fits 判定，于是整条式子掉回"整体缩小"
    // （实测 1554px 的 \boxed 被压成 300x5）。内边距用"整块宽 - 最宽行宽"实测得到，
    // 不硬编码；budget 以下的窄行原样保留，避免把本来合格的行也切碎（行数白白变多）。
    // 返回 null 表示怎么切都放不下，调用方自己决定兜底。
    const fitStack = (boxInfo, lines, rounds) => {
        let attempt = lines;
        for (let round = 0; round <= rounds; round++) {
            const candidate = stackCandidate(boxInfo, attempt);
            const hit = measure(candidate);
            if (hit.fits) return { latex: candidate, svg: hit.svg, size: hit.size };
            if (round === rounds || !hit.size || !(hit.size.w > 0)) break;

            const rows = attempt.map((line) => ({ line: line, size: svgSize(renderSvg(line, display)) }));
            const widest = rows.reduce((max, row) => Math.max(max, row.size ? row.size.w : 0), 0);
            const pad = Math.max(0, hit.size.w - widest);
            const budget = Math.max(MIN_PNG_DIM, maxW - pad);
            const next = [];
            for (const row of rows) {
                const text = pickTextArg(row.line);
                const pieces = (text && row.size && row.size.w > budget)
                    ? hardSplitText(row.line, Math.max(4, Math.floor(text.text.length * budget / row.size.w)))
                    : [row.line];
                if (pieces.length === 1) next.push(row.line);
                else for (const piece of pieces) next.push(piece);
            }
            if (next.length <= attempt.length) break;   // 一轮下来没有一行能再切，别空转
            attempt = next;
        }
        return null;
    };

    // ── 一、盒子里的内容：只在装不下时断，行数取最少；没有断点就按字数硬切 ──
    const box = splitBoxed(latex);
    if (box && box.inner.length > 0) {
        const innerPoints = scanBreakPoints(box.inner);
        let innerLines = [];
        if (innerPoints.length > 0) {
            const innerParts = splitAtPoints(box.inner, innerPoints);
            const innerChars = innerParts.reduce((sum, part) => sum + part.length, 0);
            const capacity = Math.max(8, Math.floor(innerChars * maxW / wholeSize.w * 0.95));
            // 注意 packParts 返回 {lines, separators}，这里要取 .lines
            innerLines = packParts(innerParts, capacity, innerPoints.map((point) => point.priority)).lines;
            // 估算不准导致某行仍超宽：按实测比例缩小每行字数，而不是对半切
            const evened = [];
            for (const line of innerLines) {
                const lineSize = svgSize(renderSvg(line, display));
                const overflow = lineSize && lineSize.w > maxW ? lineSize.w / maxW : 1;
                const linePoints = scanBreakPoints(line);
                if (overflow > 1.05 && linePoints.length > 0) {
                    const lineParts = splitAtPoints(line, linePoints);
                    const lineChars = lineParts.reduce((sum, part) => sum + part.length, 0);
                    evened.push(...packParts(lineParts, Math.max(6, Math.floor(lineChars / overflow)),
                                             linePoints.map((point) => point.priority)).lines);
                } else if (overflow > 1.05) {
                    evened.push(...hardSplitText(line, Math.max(4, Math.floor(line.length / overflow))));
                } else {
                    evened.push(line);
                }
            }
            innerLines = evened;
        }
        if (innerLines.length <= 1 && wholeSize.w > maxW) {
            // 完全没有断点（整句中文没有标点）：按基准字号能放几个字就切几个字
            innerLines = hardSplitText(box.inner, Math.max(4, Math.floor(maxW / (REF_EM * 1.15))));
        }
        if (innerLines.length > 1) {
            // 竖排进盒子；整块超宽时交给 fitStack 逐轮切细（每行字数是按字符占比估的，偏差可能不止一轮）。
            const hit = fitStack(box, innerLines, 2);
            if (hit) return { lines: [hit] };
        }
    }

    // ── 二、顶层运算符/箭头处断成多行，每行一张图 ──
    const points = scanBreakPoints(latex);
    if (points.length > 0) {
        const cuts = points
            .filter((point) => point.index > 0 && point.index < latex.length)
            .sort((a, b) => a.index - b.index);
        const parts = splitAtPoints(latex, cuts);
        if (parts.length > 1) {
            const cutPriorities = cuts.map((cut) => cut.priority);
            const totalChars = parts.reduce((sum, part) => sum + part.length, 0);
            const capacity = Math.max(8, Math.floor(totalChars * maxW / wholeSize.w * 0.92));
            const packed = packParts(parts, capacity, cutPriorities);
            let lines = packed.lines;
            // separators[k] 是 lines[k] 与 lines[k+1] 之间那个断点的优先级。
            // 细化（refine）会改变行数，所以这份账必须跟着一起维护，否则下面 mergeToBudget 无据可依
            // —— 上一版就是丢了这份账，导致 mergeToBudget 变成死代码、超行数时退化成"把尾部所有行拼成一行"。
            let seps = packed.separators;

            // 估计不准导致某行仍然超宽：把该行再拆一次。优先用行内断点，其次把长文本按字数硬切。
            // 返回 null 表示这一行没得拆（保持原样，交给单行缩放兜底）。
            const splitRowOnce = (line) => {
                const size = svgSize(renderSvg(line, display));
                if (!size || size.w <= maxW) return null;
                // 行内断点全部用上：不允许再 slice(1) 砍掉第一个 —— 该行的第一个断点就在行内，
                // 砍掉之后"只有两个断点的行"永远细化不了（splitAtPoints 自己会丢掉 index 0）。
                const linePoints = scanBreakPoints(line)
                    .filter((point) => point.index > 0 && point.index < line.length)
                    .sort((a, b) => a.index - b.index);
                const inner = splitAtPoints(line, linePoints);
                if (inner.length > 1) {
                    const innerChars = inner.reduce((sum, part) => sum + part.length, 0);
                    const innerCapacity = Math.max(8, Math.floor(innerChars * maxW / size.w * 0.92));
                    const repacked = packParts(inner, innerCapacity, linePoints.map((point) => point.priority));
                    if (repacked.lines.length > 1) return { rows: repacked.lines, seps: repacked.separators };
                }
                // 行内没有断点但仍然超宽：如果是"长中文"这类可切文本就按字数硬切
                // （否则整条式子只能走最后的整体缩小，实测 625px 的中文句子被压成 300x8）
                const text = pickTextArg(line);
                if (text) {
                    const pieces = hardSplitText(line, Math.max(4, Math.floor(text.text.length * maxW / size.w)));
                    if (pieces.length > 1) {
                        // 硬切出来的相邻两段之间按"最强"优先级记，后面的合并不会再动它们
                        return { rows: pieces, seps: pieces.slice(1).map(() => 0) };
                    }
                }
                return null;
            };

            // 每一轮只拆"当前仍超宽的行"，拆完再量一遍，最多两轮：
            // 一轮断点拆分之后行内可能还有别的断点/长文本可切（实测 486px 的行先按 = 切成
            // "= \text{…} = \frac{}{}"，其中第一段仍有 417px，必须再切一次才合格）。
            // 上一版只拆一轮、且不检查拆出来的行宽，于是那些超宽行只能靠"整条式子一起缩小"兜底。
            for (let round = 0; round < 2; round++) {
                const next = [];
                const nextSeps = [];
                let changed = false;
                for (let i = 0; i < lines.length; i++) {
                    const split = splitRowOnce(lines[i]);
                    if (split) {
                        changed = true;
                        for (let k = 0; k < split.rows.length; k++) {
                            if (k > 0) nextSeps.push(split.seps[k - 1] === undefined ? 0 : split.seps[k - 1]);
                            next.push(split.rows[k]);
                        }
                    } else {
                        next.push(lines[i]);
                    }
                    if (i + 1 < lines.length) nextSeps.push(seps[i]);
                }
                lines = next;
                seps = nextSeps;
                if (!changed) break;
            }
            if (lines.length > maxLines) {
                // 按断点优先级从弱到强合并相邻行（关系符/箭头保留，空格/逗号处先并）。
                // 旧写法是 lines.slice(maxLines-1).join('')：把尾部若干行拼成一条超宽行，
                // 结果整条式子都不合格 → 掉到最后的整体缩小（实测 79 项的加法链被压成 300x1 的一条线）。
                // 并列优先级时要按实测宽度挑"合并后最窄"的那对，否则会把所有内容并成一条巨行。
                const widths = lines.map((line) => {
                    const size = svgSize(renderSvg(line, display));
                    return size ? size.w : maxW;
                });
                lines = mergeToBudget(lines, seps, maxLines, widths);
            }
            const rendered = lines.map((line) => {
                const svg = renderSvg(line, display);
                return { latex: line, svg: svg, size: svgSize(svg) };
            });
            const allFit = rendered.every((entry) => entry.size && entry.size.w <= maxW);
            // 合并到上限内之后，个别行仍可能超宽（合并本来就是牺牲宽度换行数）。
            // 这种行交给 rasterize 的单行缩放兜底就够了，不再往下走去整条缩小：
            // 那会把本来合格的行也一起压小，而第三节只救得回"完全断不开的整句文本"。
            if (allFit || lines.length > 1) return { lines: rendered };
        }
    }

    // ── 三、兜底：整句长中文（\text{…} 里没有标点、断不开）按字数硬切成大字多行，而不是整体缩小 ──
    // 注意这里只处理"真的能切"的内容：hardSplitText 自己会挑最长的顶层文本宏，找不到就原样返回。
    // 旧写法是硬造一个 "\text{" + latex + "}" 再切，于是纯数学式子也被当文本切开 —— 命令名被拦腰
    // 截断（\text{\alph}）、下标括号错位（\text{}x_{1 … \text{}}）、变量连乘被渲染成直立字母。
    const chunk = Math.max(4, Math.floor(maxW / (REF_EM * 1.15)));
    const textPieces = hardSplitText(latex, chunk);
    if (textPieces.length > 1) {
        const hit = fitStack(null, textPieces, 2);
        if (hit) return { lines: [hit] };
    }

    return { single: whole, size: wholeSize };
}

/**
 * 创建一个 MathJax 转换引擎（每个实例一份 MathJax document 与字体/TeX 配置）。
 * options.cjkFamily：显式字体模式下写进 <text> 的 family；系统字体模式传 null（保持 MathJax 原样）。
 */
function createTexEngine(options) {
    const opts = options || {};
    const scriptScale = opts.scriptScale || SCRIPT_SCALE;
    const cjkFamily = opts.cjkFamily || null;

    // 延迟到真正创建引擎时才 require：只 require('./tex-engine.js') 取常量/工具函数不会加载 MathJax。
    const { mathjax } = require('mathjax-full/js/mathjax.js');
    const { TeX } = require('mathjax-full/js/input/tex.js');
    const { SVG } = require('mathjax-full/js/output/svg.js');
    const { liteAdaptor } = require('mathjax-full/js/adaptors/liteAdaptor.js');
    const { RegisterHTMLHandler } = require('mathjax-full/js/handlers/html.js');

    const adaptor = liteAdaptor();
    RegisterHTMLHandler(adaptor);
    const tex = new TeX({
        packages: require('mathjax-full/js/input/tex/AllPackages.js').AllPackages
    });
    const svg = new SVG({ fontCache: 'none' });
    const mathjaxDocument = mathjax.document('', { InputJax: tex, OutputJax: svg });

    /**
     * 转换一条公式请求。
     * request: { latex, display, sw, maxW, maxLines, color }
     *   sw —— 已按 MIN_PNG_DIM 钳过的屏幕宽度，原样作为 MathJax 的 containerWidth
     * 返回值与旧 wrapLatex 一致：{ single, size } 或 { lines: [{ svg, size, latex }] }。
     */
    function wrap(request) {
        const latex = request.latex;
        const display = request.display !== false;
        const sw = request.sw;
        const maxW = request.maxW;
        const maxLines = request.maxLines || 8;
        const color = request.color || '#FFFFFF';

        // 同一次请求里同一个式子往往要转换好几次（换行算法按实测宽度反复量：实测一条
        // 79 项的加法链调用 41 次，去重后只有 25 个不同输入）。转换是纯函数（只依赖
        // latex、display 以及本请求的容器宽度/颜色/字体状态），所以按两者记忆即可，
        // 输出与逐次转换字节一致，只是少算几遍。
        const svgMemo = new Map();
        const finalizeSvg = (rawSvg) => {
            if (!rawSvg) return rawSvg;
            let out = rawSvg.replace(/scale\(0\.707\)/g, 'scale(' + scriptScale + ')')
                .replaceAll('currentColor', color);
            if (cjkFamily && out.includes('<text')) out = applyCjkFamily(out, cjkFamily);
            return out;
        };
        const renderSvg = (latexText, isDisplay) => {
            const memoKey = (isDisplay ? 'D' : 'I') + '\u0000' + latexText;
            const memoized = svgMemo.get(memoKey);
            if (memoized !== undefined) return memoized;
            const containerNode = mathjaxDocument.convert(latexText, {
                display: isDisplay,
                em: REF_EM,
                ex: REF_EM / 2,
                containerWidth: sw
            });
            const out = adaptor.outerHTML(adaptor.firstChild(containerNode));
            if (svgMemo.size < 512) svgMemo.set(memoKey, out);
            return out;
        };
        const svgSize = (svgStr) => {
            const size = getSvgExSize(svgStr);
            if (!size) return null;
            return { w: size.w_ex * REF_EM / 2, h: size.h_ex * REF_EM / 2 };
        };

        const result = wrapLatex(latex, display, maxW, maxLines, renderSvg, svgSize);
        if (result.lines) {
            result.lines = result.lines.map((entry) => ({
                ...entry,
                svg: finalizeSvg(entry.svg)
            }));
        } else {
            result.single = finalizeSvg(result.single);
        }
        return result;
    }

    return { wrap: wrap };
}

module.exports = {
    MIN_PNG_DIM,
    REF_EM,
    SCRIPT_SCALE,
    xmlAttr,
    applyCjkFamily,
    getSvgExSize,
    createTexEngine
};
