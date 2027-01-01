#include "filemanager/viewer/ImageViewer.h"

#include "filemanager/FileManager.h"

#include "common/Event.h"
#include "common/service/Logger.h"

#include <QMutexLocker>
#include <QQmlContext>
#include <QImage>
#include <QBuffer>
#include <QMimeDatabase>
#include <QQuickView>
#include <QPainter>

#include <cstring>
#include <webp/decode.h>
#include <webp/demux.h>

namespace mod::filemanager {

namespace {

constexpr qint64 kMaxWebPFileBytes = 16 * 1024 * 1024;
constexpr qint64 kMaxWebPPixels    = 16 * 1024 * 1024;

// Minimal 30-byte RIFF/WEBP/VP8X header sniff (zero full-file read).
bool sniffAnimatedWebP(const QString &fullPath) {
    QFile file(fullPath);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QByteArray header = file.read(30);
    if (header.size() < 21) return false;
    if (std::memcmp(header.constData(), "RIFF", 4) != 0) return false;
    if (std::memcmp(header.constData() + 8, "WEBP", 4) != 0) return false;
    if (std::memcmp(header.constData() + 12, "VP8X", 4) != 0) return false;
    return (static_cast<unsigned char>(header.at(20)) & 0x02u) != 0;
}

} // namespace

// WebP 图像提供者 - 用于 Image 组件的静态预览

WebPImageProvider::WebPImageProvider() : QQuickImageProvider(QQuickImageProvider::Image), Logger("WebPImageProvider") {
}

QImage WebPImageProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    Q_UNUSED(id);

    QString pathCopy;
    {
        QMutexLocker lock(&m_pathMutex);
        pathCopy = m_currentWebPPath;
    }
    if (pathCopy.isEmpty()) {
        return QImage();
    }

    const QString fullPath = QFileInfo(pathCopy).isAbsolute()
                                 ? pathCopy
                                 : FileManager::getInstance().getCurrentPath().filePath(pathCopy);

    QFile webpFile(fullPath);
    if (!webpFile.open(QIODevice::ReadOnly)) {
        error("Could not open WebP file: {}", fullPath.toStdString());
        return QImage();
    }
    if (webpFile.size() <= 0 || webpFile.size() > kMaxWebPFileBytes) {
        error("WebP file exceeds size cap: {}", fullPath.toStdString());
        return QImage();
    }

    QByteArray webpData = webpFile.read(kMaxWebPFileBytes + 1);
    webpFile.close();
    if (webpData.isEmpty() || webpData.size() > kMaxWebPFileBytes) {
        return QImage();
    }

    // 准备 WebP 数据结构
    WebPData webp_data;
    webp_data.bytes = reinterpret_cast<const uint8_t*>(webpData.constData());
    webp_data.size = webpData.size();

    WebPDemuxer* demux = WebPDemux(&webp_data);
    if (!demux) {
        error("Failed to parse WebP headers (Demux failed): {}", fullPath.toStdString());
        return QImage();
    }

    uint32_t flags = WebPDemuxGetI(demux, WEBP_FF_FORMAT_FLAGS);
    bool isAnimation = (flags & ANIMATION_FLAG);
    int width = WebPDemuxGetI(demux, WEBP_FF_CANVAS_WIDTH);
    int height = WebPDemuxGetI(demux, WEBP_FF_CANVAS_HEIGHT);
    WebPDemuxDelete(demux);

    if (width <= 0 || height <= 0 || qint64(width) * height > kMaxWebPPixels) {
        error("WebP dimensions exceed pixel cap: {}x{}", width, height);
        return QImage();
    }

    QImage resultImage;

    if (isAnimation) {
        // 使用 WebPAnimDecoder 提取第一帧
        WebPAnimDecoderOptions dec_options;
        if (WebPAnimDecoderOptionsInit(&dec_options)) {
            dec_options.color_mode = MODE_RGBA;
            dec_options.use_threads = 0; // 仅提取一帧，不需要多线程开销

            WebPAnimDecoder* decoder = WebPAnimDecoderNew(&webp_data, &dec_options);
            if (decoder) {
                uint8_t* buf = nullptr;
                int timestamp = 0;

                if (WebPAnimDecoderGetNext(decoder, &buf, &timestamp)) {
                    QImage frame(buf, width, height, width * 4, QImage::Format_RGBA8888);
                    resultImage = frame.copy();
                } else {
                    error("Failed to get first frame from animation: {}", fullPath.toStdString());
                }
                WebPAnimDecoderDelete(decoder);
            } else {
                error("Failed to create AnimDecoder for animation file: {}", fullPath.toStdString());
            }
        }
    } else {
        // 非动画图片：把 WebPFree 作为 QImage cleanup 回调，避免整图 copy()。
        uint8_t* decoded = WebPDecodeRGBA(webp_data.bytes, webp_data.size, &width, &height);
        if (decoded) {
            resultImage = QImage(
                decoded,
                width,
                height,
                width * 4,
                QImage::Format_RGBA8888,
                [](void* ptr) { WebPFree(ptr); },
                decoded
            );
        } else {
            error("Failed to decode static WebP image via WebPDecodeRGBA: {}", fullPath.toStdString());
        }
    }

    if (resultImage.isNull()) {
        return QImage();
    }

    if (size) {
        *size = resultImage.size();
    }
    if (requestedSize.isValid() && requestedSize.width() > 0 && requestedSize.height() > 0
        && (resultImage.width() > requestedSize.width() || resultImage.height() > requestedSize.height())) {
        resultImage = resultImage.scaled(requestedSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }

    return resultImage;
}

void WebPImageProvider::setCurrentWebPPath(const QString &path) {
    QMutexLocker lock(&m_pathMutex);
    m_currentWebPPath = path;
}

// ================= WebPAnimatedImage =================

WebPAnimatedImage::WebPAnimatedImage(QQuickItem *parent) 
    : QQuickPaintedItem(parent), Logger("WebPAnimatedImage") 
{
    setOpaquePainting(false);
    // 使用高精度定时器保证动画平滑
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &WebPAnimatedImage::onTimeout);
    m_timer.setSingleShot(true); 
}

WebPAnimatedImage::~WebPAnimatedImage() {
    clear();
}

void WebPAnimatedImage::paint(QPainter *painter) {
    if (!m_currentFrame.isNull()) {
        QRectF targetRect(0, 0, width(), height());
        // 高质量缩放渲染
        painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->drawImage(targetRect, m_currentFrame);
    }
}

QString WebPAnimatedImage::source() const {
    return m_source;
}

void WebPAnimatedImage::setSource(const QString &source) {
    if (m_source == source) return;
    m_source = source;
    load();
    emit sourceChanged();
}

bool WebPAnimatedImage::running() const {
    return m_running;
}

void WebPAnimatedImage::updateTimerState() {
    if (m_running && isVisible() && m_decoder) {
        if (!m_timer.isActive()) m_timer.start(0);
    } else {
        m_timer.stop();
    }
}

void WebPAnimatedImage::itemChange(ItemChange change, const ItemChangeData &value) {
    QQuickPaintedItem::itemChange(change, value);
    if (change == ItemVisibleHasChanged) {
        updateTimerState();
    }
}

void WebPAnimatedImage::setRunning(bool running) {
    if (m_running == running) return;
    m_running = running;
    updateTimerState();
    emit runningChanged();
}

void WebPAnimatedImage::clear() {
    m_timer.stop();
    if (m_decoder) {
        WebPAnimDecoderDelete(m_decoder);
        m_decoder = nullptr;
    }
    m_webpData.clear();
    m_currentFrame = QImage();
    m_prevTimestamp = 0;
    m_justReset = false;
    update();
}

void WebPAnimatedImage::load() {
    clear();
    if (m_source.isEmpty()) return;

    // 移除 file:// 协议前缀
    QString path = m_source;
    if (path.startsWith("file://")) {
#ifdef Q_OS_WIN
        path = path.mid(8);
#else
        path = path.mid(7);
#endif
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        error("Failed to open WebP file: {}", path.toStdString());
        return;
    }
    if (file.size() <= 0 || file.size() > kMaxWebPFileBytes) {
        error("Animated WebP exceeds size cap: {}", path.toStdString());
        return;
    }

    m_webpData = file.read(kMaxWebPFileBytes + 1);
    file.close();
    if (m_webpData.isEmpty() || m_webpData.size() > kMaxWebPFileBytes) {
        m_webpData.clear();
        return;
    }

    WebPData webp_data;
    webp_data.bytes = reinterpret_cast<const uint8_t*>(m_webpData.constData());
    webp_data.size = m_webpData.size();

    // 初始化解码器
    WebPAnimDecoderOptions dec_options;
    if (!WebPAnimDecoderOptionsInit(&dec_options)) {
        error("Version mismatch for WebPAnimDecoderOptionsInit");
        return;
    }
    dec_options.color_mode = MODE_RGBA;
    dec_options.use_threads = 1;

    m_decoder = WebPAnimDecoderNew(&webp_data, &dec_options);
    if (!m_decoder) {
        error("Failed to create WebPAnimDecoder");
        return;
    }

    // 设置隐式大小供 QML 使用
    WebPAnimInfo anim_info;
    if (WebPAnimDecoderGetInfo(m_decoder, &anim_info)) {
        if (anim_info.canvas_width == 0 || anim_info.canvas_height == 0
            || qint64(anim_info.canvas_width) * anim_info.canvas_height > kMaxWebPPixels) {
            error("Animated WebP exceeds pixel cap: {}x{}", anim_info.canvas_width, anim_info.canvas_height);
            clear();
            return;
        }
        setImplicitWidth(anim_info.canvas_width);
        setImplicitHeight(anim_info.canvas_height);
        info("Loaded animated WebP: {}x{}, {} frames, {} loop count",
             anim_info.canvas_width, anim_info.canvas_height,
             anim_info.frame_count, anim_info.loop_count);
    }

    updateTimerState();
}

void WebPAnimatedImage::onTimeout() {
    if (!m_decoder || !m_running || !isVisible()) return;

    uint8_t* buf = nullptr;
    int timestamp = 0;

    if (WebPAnimDecoderGetNext(m_decoder, &buf, &timestamp)) {
        m_justReset = false;
        WebPAnimInfo anim_info;
        WebPAnimDecoderGetInfo(m_decoder, &anim_info);

        QImage frame(buf, anim_info.canvas_width, anim_info.canvas_height,
                     anim_info.canvas_width * 4, QImage::Format_RGBA8888);
        m_currentFrame = frame.copy();
        update();

        // 计算帧间隔并限制最小值以降低 CPU 占用
        int duration = timestamp - m_prevTimestamp;
        if (duration < 0) duration = 0;
        if (duration < 20) duration = 20;
        m_prevTimestamp = timestamp;
        m_timer.start(duration);
    } else if (m_justReset) {
        // 连续两次失败说明动画文件损坏，停止定时器避免 start(0) 死循环占满 CPU。
        warn("Corrupt animated WebP stopped after failed reset");
        m_timer.stop();
        m_justReset = false;
    } else {
        // 循环播放：重置解码器重新开始
        WebPAnimDecoderReset(m_decoder);
        m_prevTimestamp = 0;
        m_justReset = true;
        m_timer.start(20);
    }
}

// ================= ImageViewer =================

ImageViewer::ImageViewer(QObject *parent) : QObject(parent), Logger("ImageViewer") {
    m_webpProvider = new WebPImageProvider();
    
    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView &view, QQmlContext *context) {
        context->setContextProperty("imageViewer", this);
        view.engine()->addImageProvider("webp", m_webpProvider);
        // 在 QML 中注册 WebPAnimatedImage 组件
        qmlRegisterType<WebPAnimatedImage>("Mod.FileManager", 1, 0, "WebPAnimatedImage");
    });
}

QString ImageViewer::source() const {
    if (m_openingFileName.isEmpty())
        return "";
    
    // WebP 图片返回 provider 路径供静态预览
    // 每次打开都带唯一 revision，避免不同 WebP 共用同一个 image:// 缓存 key 而显示旧图
    if (isWebP()) {
        const_cast<WebPImageProvider*>(m_webpProvider)->setCurrentWebPPath(fullPath());
        return QString("image://webp/current?rev=%1").arg(m_sourceRevision);
    }
    
    return QString("file://%1").arg(fullPath());
}

QString ImageViewer::fullPath() const {
    if (!m_absolutePath.isEmpty()) return m_absolutePath;
    if (m_openingFileName.isEmpty()) return "";
    return FileManager::getInstance().getCurrentPath().filePath(m_openingFileName);
}

bool ImageViewer::isWebP() const {
    return m_openingFileName.toLower().endsWith(".webp");
}

bool ImageViewer::isAnimatedWebP() const { return m_isAnimatedWebP; }

void ImageViewer::open(const QString &path) {
    m_absolutePath.clear();
    m_openingFileName = path;
    m_isAnimatedWebP  = isWebP() && sniffAnimatedWebP(fullPath());
    ++m_sourceRevision;
    emit sourceChanged();
}

bool ImageViewer::openAbsolute(const QString &path) {
    const QFileInfo file(path);
    if (!file.isAbsolute() || !file.isFile() || !file.isReadable()) {
        warn("拒绝打开无效的绝对图片路径: {}", path.toStdString());
        return false;
    }

    m_absolutePath    = file.canonicalFilePath();
    m_openingFileName = file.fileName();
    m_isAnimatedWebP  = isWebP() && sniffAnimatedWebP(m_absolutePath);
    ++m_sourceRevision;
    emit sourceChanged();
    return true;
}

} // namespace mod::filemanager