#include "TerminalSession.h"

#include <QFontMetricsF>
#include <QKeyEvent>
#include <QPainter>
#include <QVariantMap>
#include <QWheelEvent>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <grp.h>
#include <pty.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr int kMaxScrollback = 1000;
constexpr int kMaxTabs = 4;
constexpr qreal kPadX = 32.0;
constexpr qreal kPadY = 15.0;

const QColor kDefaultFg(QStringLiteral("#EEF0ED"));
const QColor kMutedFg(QStringLiteral("#B6BEBC"));
const QColor kViewportBg(QStringLiteral("#111517"));
const QColor kCursorAccent(QStringLiteral("#FFAC83"));

// Astra 6.2 harmonized ANSI 16-color palette
const QColor kAnsiNormal[8] = {
    QColor(QStringLiteral("#1D2225")), // 0 black
    QColor(QStringLiteral("#F2A29B")), // 1 red (Astra DANGER)
    QColor(QStringLiteral("#86D4A9")), // 2 green (Astra GREEN)
    QColor(QStringLiteral("#FFAC83")), // 3 yellow (Astra ACC)
    QColor(QStringLiteral("#8EB3E6")), // 4 blue
    QColor(QStringLiteral("#CFA3E0")), // 5 magenta
    QColor(QStringLiteral("#8EC5D6")), // 6 cyan
    QColor(QStringLiteral("#EEF0ED")), // 7 white (Astra WHITE)
};

const QColor kAnsiBright[8] = {
    QColor(QStringLiteral("#929E9C")), // 8 bright black (Astra SUB)
    QColor(QStringLiteral("#F7B8B2")), // 9 bright red
    QColor(QStringLiteral("#A2E3BF")), // 10 bright green
    QColor(QStringLiteral("#FFC2A3")), // 11 bright yellow
    QColor(QStringLiteral("#A9C8F0")), // 12 bright blue
    QColor(QStringLiteral("#DEC0EC")), // 13 bright magenta
    QColor(QStringLiteral("#AED9E6")), // 14 bright cyan
    QColor(QStringLiteral("#FFFFFF")), // 15 bright white
};

} // namespace

// ============================================================================
// TerminalTab
// ============================================================================

TerminalTab::TerminalTab(const QString &title, const QString &command, int cols, int rows, QObject *parent)
    : QObject(parent)
    , m_title(title)
    , m_cols(std::max(20, cols))
    , m_rows(std::max(4, rows))
    , m_scrollBottom(std::max(3, rows - 1))
{
    m_emptyRow.assign(m_cols, TermCell{});
    clearGrid(m_grid, m_cols, m_rows);
    spawn(command);
}

TerminalTab::~TerminalTab() {
    if (m_notifier) {
        m_notifier->setEnabled(false);
        delete m_notifier;
        m_notifier = nullptr;
    }
    if (m_masterFd >= 0) {
        ::close(m_masterFd);
        m_masterFd = -1;
    }
    if (m_childPid > 0) {
        ::kill(m_childPid, SIGHUP);
        ::waitpid(m_childPid, nullptr, WNOHANG);
        m_childPid = -1;
    }
}

void TerminalTab::clearGrid(std::vector<TermRow> &grid, int cols, int rows) {
    grid.assign(rows, TermRow(cols, TermCell{}));
}

void TerminalTab::spawn(const QString &command) {
    struct winsize ws {};
    ws.ws_col = static_cast<unsigned short>(m_cols);
    ws.ws_row = static_cast<unsigned short>(m_rows);

    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) {
        const QString err = QStringLiteral("[nodectl: forkpty failed]\r\n");
        const QByteArray bytes = err.toUtf8();
        feedBytes(bytes.constData(), bytes.size());
        return;
    }

    if (pid == 0) {
        // Child process: drop privileges to onevps if launched as root
        if (::geteuid() == 0) {
            if (struct passwd *pw = ::getpwnam("onevps")) {
                (void)::initgroups(pw->pw_name, pw->pw_gid);
                (void)::setgid(pw->pw_gid);
                (void)::setuid(pw->pw_uid);
                ::setenv("HOME", pw->pw_dir, 1);
                ::setenv("USER", pw->pw_name, 1);
                ::setenv("LOGNAME", pw->pw_name, 1);
                ::setenv("SHELL", pw->pw_shell && pw->pw_shell[0] ? pw->pw_shell : "/bin/bash", 1);
                (void)::chdir(pw->pw_dir);
            }
        } else {
            const char *home = ::getenv("HOME");
            if (home && home[0]) {
                (void)::chdir(home);
            }
        }

        ::setenv("TERM", "xterm-256color", 1);
        ::setenv("COLORTERM", "truecolor", 1);
        ::setenv("LANG", "en_US.UTF-8", 1);

        if (command.isEmpty()) {
            const char *argv[] = {"/bin/bash", "-l", nullptr};
            ::execvp(argv[0], const_cast<char *const *>(argv));
        } else {
            const QByteArray cmdBytes = command.toUtf8();
            const char *argv[] = {"/bin/bash", "-lc", cmdBytes.constData(), nullptr};
            ::execvp(argv[0], const_cast<char *const *>(argv));
        }
        ::_exit(127);
    }

    m_masterFd = master;
    m_childPid = pid;
    const int flags = ::fcntl(m_masterFd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(m_masterFd, F_SETFL, flags | O_NONBLOCK);
    }

    m_notifier = new QSocketNotifier(m_masterFd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &TerminalTab::onReadable);
}

void TerminalTab::onReadable() {
    if (m_masterFd < 0) return;

    char buf[4096];
    bool anyData = false;
    while (true) {
        const ssize_t n = ::read(m_masterFd, buf, sizeof(buf));
        if (n > 0) {
            feedBytes(buf, static_cast<int>(n));
            anyData = true;
        } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            if (m_notifier) {
                m_notifier->setEnabled(false);
            }
            ::close(m_masterFd);
            m_masterFd = -1;
            if (m_childPid > 0) {
                ::waitpid(m_childPid, nullptr, WNOHANG);
                m_childPid = -1;
            }
            const QByteArray msg = "\r\n[session exited]\r\n";
            feedBytes(msg.constData(), msg.size());
            emit updated();
            emit exited();
            return;
        } else {
            break;
        }
    }

    if (anyData) {
        emit updated();
    }
}

void TerminalTab::resize(int cols, int rows) {
    cols = std::max(20, cols);
    rows = std::max(4, rows);
    if (cols == m_cols && rows == m_rows) return;

    std::vector<TermRow> nextGrid(rows, TermRow(cols, TermCell{}));
    const int copyRows = std::min(rows, m_rows);
    const int copyCols = std::min(cols, m_cols);
    const int srcOffset = std::max(0, m_rows - rows);

    for (int r = 0; r < copyRows; ++r) {
        for (int c = 0; c < copyCols; ++c) {
            nextGrid[r][c] = m_grid[srcOffset + r][c];
        }
    }

    m_grid = std::move(nextGrid);
    m_emptyRow.assign(cols, TermCell{});
    m_cols = cols;
    m_rows = rows;
    m_cursorRow = std::clamp(m_cursorRow - srcOffset, 0, m_rows - 1);
    m_cursorCol = std::clamp(m_cursorCol, 0, m_cols - 1);
    m_scrollTop = 0;
    m_scrollBottom = m_rows - 1;
    m_pendingWrap = false;

    if (m_masterFd >= 0) {
        struct winsize ws {};
        ws.ws_col = static_cast<unsigned short>(m_cols);
        ws.ws_row = static_cast<unsigned short>(m_rows);
        ::ioctl(m_masterFd, TIOCSWINSZ, &ws);
    }
    emit updated();
}

void TerminalTab::writeBytes(const QByteArray &data) {
    if (m_masterFd < 0 || data.isEmpty()) return;
    resetScroll();
    const char *ptr = data.constData();
    ssize_t remaining = data.size();
    while (remaining > 0) {
        const ssize_t written = ::write(m_masterFd, ptr, static_cast<size_t>(remaining));
        if (written > 0) {
            ptr += written;
            remaining -= written;
        } else if (written < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

void TerminalTab::sendMouseEvent(int button, bool pressed, int col, int row) {
    if (m_masterFd < 0 || m_mouseMode == 0) return;
    col = std::clamp(col, 1, m_cols);
    row = std::clamp(row, 1, m_rows);
    if (m_sgrMouse) {
        const QByteArray seq = QStringLiteral("\x1b[<%1;%2;%3%4")
            .arg(button)
            .arg(col)
            .arg(row)
            .arg(pressed ? QLatin1Char('M') : QLatin1Char('m'))
            .toLatin1();
        writeBytes(seq);
    } else if (col <= 223 && row <= 223) {
        QByteArray seq("\x1b[M", 3);
        seq.append(static_cast<char>(32 + (pressed ? button : 3)));
        seq.append(static_cast<char>(32 + col));
        seq.append(static_cast<char>(32 + row));
        writeBytes(seq);
    }
}

void TerminalTab::scrollBy(int deltaLines) {
    if (m_inAltScreen) return;
    const int maxOff = static_cast<int>(m_scrollback.size());
    const int next = std::clamp(m_scrollOffset + deltaLines, 0, maxOff);
    if (next != m_scrollOffset) {
        m_scrollOffset = next;
        emit updated();
    }
}

void TerminalTab::resetScroll() {
    if (m_scrollOffset != 0) {
        m_scrollOffset = 0;
        emit updated();
    }
}

const TermRow &TerminalTab::visibleRow(int row) const {
    if (row < 0 || row >= m_rows) return m_emptyRow;
    if (m_inAltScreen || m_scrollOffset == 0) {
        return m_grid[row];
    }
    const int sbSize = static_cast<int>(m_scrollback.size());
    const int virtualIndex = sbSize - m_scrollOffset + row;
    if (virtualIndex < 0) {
        return m_emptyRow;
    }
    if (virtualIndex < sbSize) {
        return m_scrollback[virtualIndex];
    }
    const int gridIdx = virtualIndex - sbSize;
    if (gridIdx >= 0 && gridIdx < m_rows) {
        return m_grid[gridIdx];
    }
    return m_emptyRow;
}

void TerminalTab::feedBytes(const char *data, int len) {
    for (int i = 0; i < len; ++i) {
        const unsigned char b = static_cast<unsigned char>(data[i]);

        // Decode UTF-8 multi-byte sequences in Ground state
        if (m_state == ParseState::Ground) {
            if (m_utf8Remaining > 0) {
                if ((b & 0xC0) == 0x80) {
                    m_utf8Codepoint = (m_utf8Codepoint << 6) | (b & 0x3F);
                    if (--m_utf8Remaining == 0) {
                        handleCodepoint(m_utf8Codepoint);
                    }
                    continue;
                }
                // Invalid continuation byte: reset decoder and reprocess b
                m_utf8Remaining = 0;
            }
            if (b < 0x80) {
                handleCodepoint(static_cast<char32_t>(b));
            } else if ((b & 0xE0) == 0xC0) {
                m_utf8Codepoint = b & 0x1F;
                m_utf8Remaining = 1;
            } else if ((b & 0xF0) == 0xE0) {
                m_utf8Codepoint = b & 0x0F;
                m_utf8Remaining = 2;
            } else if ((b & 0xF8) == 0xF0) {
                m_utf8Codepoint = b & 0x07;
                m_utf8Remaining = 3;
            }
        } else {
            handleCodepoint(static_cast<char32_t>(b));
        }
    }
}

void TerminalTab::handleCodepoint(char32_t cp) {
    switch (m_state) {
    case ParseState::Ground:
        switch (cp) {
        case 0x1B: // ESC
            m_state = ParseState::Esc;
            return;
        case '\r':
            m_cursorCol = 0;
            m_pendingWrap = false;
            return;
        case '\n':
        case '\v':
        case '\f':
            lineFeed();
            return;
        case '\b':
            m_pendingWrap = false;
            if (m_cursorCol > 0) --m_cursorCol;
            return;
        case '\t': {
            m_pendingWrap = false;
            const int nextTab = ((m_cursorCol / 8) + 1) * 8;
            m_cursorCol = std::min(m_cols - 1, nextTab);
            return;
        }
        case '\a':
        case 0x00:
        case 0x0E:
        case 0x0F:
            return;
        default:
            if (cp >= 0x20) {
                putChar(cp);
            }
            return;
        }

    case ParseState::Esc:
        if (cp == '[') {
            m_csiBuf.clear();
            m_state = ParseState::Csi;
        } else if (cp == ']') {
            m_state = ParseState::Osc;
        } else if (cp == '(' || cp == ')' || cp == '*' || cp == '+') {
            m_state = ParseState::Charset;
        } else if (cp == '7') {
            m_savedRow = m_cursorRow;
            m_savedCol = m_cursorCol;
            m_state = ParseState::Ground;
        } else if (cp == '8') {
            m_cursorRow = std::clamp(m_savedRow, 0, m_rows - 1);
            m_cursorCol = std::clamp(m_savedCol, 0, m_cols - 1);
            m_pendingWrap = false;
            m_state = ParseState::Ground;
        } else if (cp == 'M') {
            reverseIndex();
            m_state = ParseState::Ground;
        } else if (cp == 'D') {
            lineFeed();
            m_state = ParseState::Ground;
        } else if (cp == 'E') {
            m_cursorCol = 0;
            lineFeed();
            m_state = ParseState::Ground;
        } else if (cp == 'c') {
            clearGrid(m_grid, m_cols, m_rows);
            m_cursorRow = 0;
            m_cursorCol = 0;
            m_pendingWrap = false;
            m_appCursorKeys = false;
            m_mouseMode = 0;
            m_sgrMouse = false;
            m_altScroll = false;
            m_fg = kDefaultFg;
            m_bg = QColor();
            m_bold = m_dim = m_inverse = false;
            m_state = ParseState::Ground;
        } else {
            m_state = ParseState::Ground;
        }
        return;

    case ParseState::Charset:
        m_state = ParseState::Ground;
        return;

    case ParseState::Osc:
        if (cp == 0x07) {
            m_state = ParseState::Ground;
        } else if (cp == 0x1B) {
            m_state = ParseState::OscEsc;
        }
        return;

    case ParseState::OscEsc:
        m_state = (cp == '\\') ? ParseState::Ground : ParseState::Osc;
        return;

    case ParseState::Csi:
        if (cp >= 0x40 && cp <= 0x7E) {
            handleCsi(static_cast<char>(cp));
            m_state = ParseState::Ground;
        } else if (cp == 0x1B) {
            m_state = ParseState::Esc;
        } else if (m_csiBuf.size() < 128) {
            m_csiBuf.append(static_cast<char>(cp));
        }
        return;
    }
}

void TerminalTab::handleCsi(char finalByte) {
    bool isPrivate = false;
    QByteArray raw = m_csiBuf;
    if (!raw.isEmpty() && (raw[0] == '?' || raw[0] == '>' || raw[0] == '=')) {
        isPrivate = (raw[0] == '?');
        raw = raw.mid(1);
    }

    std::vector<int> params;
    if (!raw.isEmpty()) {
        for (const QByteArray &tok : raw.split(';')) {
            bool ok = false;
            const int v = tok.toInt(&ok);
            params.push_back(ok ? v : 0);
        }
    }
    auto p = [&](size_t idx, int def) -> int {
        if (idx >= params.size() || params[idx] == 0) return def;
        return params[idx];
    };

    if (isPrivate) {
        if (finalByte == 'h' || finalByte == 'l') {
            const bool enable = (finalByte == 'h');
            for (int mode : params) {
                if (mode == 1) {
                    m_appCursorKeys = enable;
                } else if (mode == 25) {
                    m_cursorVisible = enable;
                } else if (mode == 1000 || mode == 1002 || mode == 1003) {
                    if (enable) {
                        m_mouseMode = mode;
                    } else if (m_mouseMode == mode) {
                        m_mouseMode = 0;
                    }
                } else if (mode == 1006) {
                    m_sgrMouse = enable;
                } else if (mode == 1007) {
                    m_altScroll = enable;
                } else if (mode == 1049 || mode == 47 || mode == 1047) {
                    if (enable) enterAltScreen();
                    else leaveAltScreen();
                }
            }
        }
        return;
    }

    switch (finalByte) {
    case 'm':
        applySgr(params);
        break;
    case 'A':
        m_pendingWrap = false;
        m_cursorRow = std::max(m_scrollTop, m_cursorRow - p(0, 1));
        break;
    case 'B':
    case 'e':
        m_pendingWrap = false;
        m_cursorRow = std::min(m_scrollBottom, m_cursorRow + p(0, 1));
        break;
    case 'C':
    case 'a':
        m_pendingWrap = false;
        m_cursorCol = std::min(m_cols - 1, m_cursorCol + p(0, 1));
        break;
    case 'D':
        m_pendingWrap = false;
        m_cursorCol = std::max(0, m_cursorCol - p(0, 1));
        break;
    case 'E':
        m_pendingWrap = false;
        m_cursorCol = 0;
        m_cursorRow = std::min(m_scrollBottom, m_cursorRow + p(0, 1));
        break;
    case 'F':
        m_pendingWrap = false;
        m_cursorCol = 0;
        m_cursorRow = std::max(m_scrollTop, m_cursorRow - p(0, 1));
        break;
    case 'G':
    case '`':
        m_pendingWrap = false;
        m_cursorCol = std::clamp(p(0, 1) - 1, 0, m_cols - 1);
        break;
    case 'd':
        m_pendingWrap = false;
        m_cursorRow = std::clamp(p(0, 1) - 1, 0, m_rows - 1);
        break;
    case 'H':
    case 'f':
        m_pendingWrap = false;
        m_cursorRow = std::clamp(p(0, 1) - 1, 0, m_rows - 1);
        m_cursorCol = std::clamp(p(1, 1) - 1, 0, m_cols - 1);
        break;
    case 'J': {
        const int mode = params.empty() ? 0 : params[0];
        TermCell blank;
        blank.bg = m_bg;
        if (mode == 0) {
            for (int c = m_cursorCol; c < m_cols; ++c) m_grid[m_cursorRow][c] = blank;
            for (int r = m_cursorRow + 1; r < m_rows; ++r) m_grid[r].assign(m_cols, blank);
        } else if (mode == 1) {
            for (int r = 0; r < m_cursorRow; ++r) m_grid[r].assign(m_cols, blank);
            for (int c = 0; c <= m_cursorCol; ++c) m_grid[m_cursorRow][c] = blank;
        } else if (mode == 2 || mode == 3) {
            for (int r = 0; r < m_rows; ++r) m_grid[r].assign(m_cols, blank);
            if (mode == 3) m_scrollback.clear();
        }
        break;
    }
    case 'K': {
        const int mode = params.empty() ? 0 : params[0];
        TermCell blank;
        blank.bg = m_bg;
        if (mode == 0) {
            for (int c = m_cursorCol; c < m_cols; ++c) m_grid[m_cursorRow][c] = blank;
        } else if (mode == 1) {
            for (int c = 0; c <= m_cursorCol; ++c) m_grid[m_cursorRow][c] = blank;
        } else if (mode == 2) {
            m_grid[m_cursorRow].assign(m_cols, blank);
        }
        break;
    }
    case 'L': { // Insert lines
        const int n = p(0, 1);
        if (m_cursorRow >= m_scrollTop && m_cursorRow <= m_scrollBottom) {
            scrollDown(m_cursorRow, m_scrollBottom, n);
        }
        break;
    }
    case 'M': { // Delete lines
        const int n = p(0, 1);
        if (m_cursorRow >= m_scrollTop && m_cursorRow <= m_scrollBottom) {
            scrollUp(m_cursorRow, m_scrollBottom, n);
        }
        break;
    }
    case 'P': { // Delete chars
        const int n = std::min(p(0, 1), m_cols - m_cursorCol);
        auto &row = m_grid[m_cursorRow];
        for (int c = m_cursorCol; c < m_cols - n; ++c) row[c] = row[c + n];
        for (int c = m_cols - n; c < m_cols; ++c) row[c] = TermCell{};
        break;
    }
    case '@': { // Insert chars
        const int n = std::min(p(0, 1), m_cols - m_cursorCol);
        auto &row = m_grid[m_cursorRow];
        for (int c = m_cols - 1; c >= m_cursorCol + n; --c) row[c] = row[c - n];
        for (int c = m_cursorCol; c < m_cursorCol + n; ++c) row[c] = TermCell{};
        break;
    }
    case 'X': { // Erase chars
        const int n = std::min(p(0, 1), m_cols - m_cursorCol);
        for (int c = m_cursorCol; c < m_cursorCol + n; ++c) m_grid[m_cursorRow][c] = TermCell{};
        break;
    }
    case 'S':
        scrollUp(m_scrollTop, m_scrollBottom, p(0, 1));
        break;
    case 'T':
        scrollDown(m_scrollTop, m_scrollBottom, p(0, 1));
        break;
    case 'r': {
        const int top = std::clamp(p(0, 1) - 1, 0, m_rows - 1);
        const int bot = std::clamp(p(1, m_rows) - 1, 0, m_rows - 1);
        if (top < bot) {
            m_scrollTop = top;
            m_scrollBottom = bot;
            m_cursorRow = 0;
            m_cursorCol = 0;
            m_pendingWrap = false;
        }
        break;
    }
    case 's':
        m_savedRow = m_cursorRow;
        m_savedCol = m_cursorCol;
        break;
    case 'u':
        m_cursorRow = std::clamp(m_savedRow, 0, m_rows - 1);
        m_cursorCol = std::clamp(m_savedCol, 0, m_cols - 1);
        break;
    case 'n':
        if (!params.empty() && params[0] == 6 && m_masterFd >= 0) {
            const QByteArray reply = QStringLiteral("\x1b[%1;%2R")
                                         .arg(m_cursorRow + 1)
                                         .arg(m_cursorCol + 1)
                                         .toLatin1();
            (void)::write(m_masterFd, reply.constData(), static_cast<size_t>(reply.size()));
        }
        break;
    default:
        break;
    }
}

QColor TerminalTab::ansi16Color(int idx, bool bright) {
    idx = std::clamp(idx, 0, 7);
    return bright ? kAnsiBright[idx] : kAnsiNormal[idx];
}

QColor TerminalTab::ansi256Color(int idx) {
    if (idx < 0) return kDefaultFg;
    if (idx < 8) return kAnsiNormal[idx];
    if (idx < 16) return kAnsiBright[idx - 8];
    if (idx < 232) {
        const int c = idx - 16;
        const int r = (c / 36) ? (55 + (c / 36) * 40) : 0;
        const int g = ((c / 6) % 6) ? (55 + ((c / 6) % 6) * 40) : 0;
        const int b = (c % 6) ? (55 + (c % 6) * 40) : 0;
        return QColor(r, g, b);
    }
    const int gray = 8 + (idx - 232) * 10;
    return QColor(gray, gray, gray);
}

void TerminalTab::applySgr(const std::vector<int> &params) {
    if (params.empty()) {
        m_fg = kDefaultFg;
        m_bg = QColor();
        m_bold = m_dim = m_inverse = false;
        return;
    }

    for (size_t i = 0; i < params.size(); ++i) {
        const int code = params[i];
        if (code == 0) {
            m_fg = kDefaultFg;
            m_bg = QColor();
            m_bold = m_dim = m_inverse = false;
        } else if (code == 1) {
            m_bold = true;
        } else if (code == 2) {
            m_dim = true;
        } else if (code == 7) {
            m_inverse = true;
        } else if (code == 22) {
            m_bold = m_dim = false;
        } else if (code == 27) {
            m_inverse = false;
        } else if (code >= 30 && code <= 37) {
            m_fg = ansi16Color(code - 30, m_bold);
        } else if (code == 39) {
            m_fg = kDefaultFg;
        } else if (code >= 40 && code <= 47) {
            m_bg = ansi16Color(code - 40, false);
        } else if (code == 49) {
            m_bg = QColor();
        } else if (code >= 90 && code <= 97) {
            m_fg = ansi16Color(code - 90, true);
        } else if (code >= 100 && code <= 107) {
            m_bg = ansi16Color(code - 100, true);
        } else if (code == 38 || code == 48) {
            const bool isFg = (code == 38);
            if (i + 2 < params.size() && params[i + 1] == 5) {
                const QColor c = ansi256Color(params[i + 2]);
                if (isFg) m_fg = c; else m_bg = c;
                i += 2;
            } else if (i + 4 < params.size() && params[i + 1] == 2) {
                const QColor c(std::clamp(params[i + 2], 0, 255),
                               std::clamp(params[i + 3], 0, 255),
                               std::clamp(params[i + 4], 0, 255));
                if (isFg) m_fg = c; else m_bg = c;
                i += 4;
            }
        }
    }
}

void TerminalTab::putChar(char32_t cp) {
    if (m_pendingWrap) {
        m_cursorCol = 0;
        lineFeed();
        m_pendingWrap = false;
    }

    TermCell cell;
    cell.ch = cp;
    cell.fg = m_dim ? kMutedFg : m_fg;
    cell.bg = m_bg;
    cell.bold = m_bold;
    cell.inverse = m_inverse;

    m_grid[m_cursorRow][m_cursorCol] = cell;
    if (m_cursorCol + 1 >= m_cols) {
        m_pendingWrap = true;
    } else {
        ++m_cursorCol;
    }
}

void TerminalTab::lineFeed() {
    m_pendingWrap = false;
    if (m_cursorRow == m_scrollBottom) {
        scrollUp(m_scrollTop, m_scrollBottom, 1);
    } else if (m_cursorRow + 1 < m_rows) {
        ++m_cursorRow;
    }
}

void TerminalTab::reverseIndex() {
    m_pendingWrap = false;
    if (m_cursorRow == m_scrollTop) {
        scrollDown(m_scrollTop, m_scrollBottom, 1);
    } else if (m_cursorRow > 0) {
        --m_cursorRow;
    }
}

void TerminalTab::scrollUp(int top, int bottom, int count) {
    count = std::clamp(count, 1, bottom - top + 1);
    for (int k = 0; k < count; ++k) {
        if (!m_inAltScreen && top == 0 && bottom == m_rows - 1) {
            m_scrollback.push_back(m_grid[0]);
            if (static_cast<int>(m_scrollback.size()) > kMaxScrollback) {
                m_scrollback.pop_front();
            }
            if (m_scrollOffset > 0) {
                m_scrollOffset = std::min(m_scrollOffset + 1, static_cast<int>(m_scrollback.size()));
            }
        }
        for (int r = top; r < bottom; ++r) {
            m_grid[r] = std::move(m_grid[r + 1]);
        }
        m_grid[bottom].assign(m_cols, TermCell{});
    }
}

void TerminalTab::scrollDown(int top, int bottom, int count) {
    count = std::clamp(count, 1, bottom - top + 1);
    for (int k = 0; k < count; ++k) {
        for (int r = bottom; r > top; --r) {
            m_grid[r] = std::move(m_grid[r - 1]);
        }
        m_grid[top].assign(m_cols, TermCell{});
    }
}

void TerminalTab::enterAltScreen() {
    if (m_inAltScreen) return;
    m_altGrid = m_grid;
    m_savedRow = m_cursorRow;
    m_savedCol = m_cursorCol;
    clearGrid(m_grid, m_cols, m_rows);
    m_cursorRow = 0;
    m_cursorCol = 0;
    m_scrollOffset = 0;
    m_inAltScreen = true;
}

void TerminalTab::leaveAltScreen() {
    if (!m_inAltScreen) return;
    if (static_cast<int>(m_altGrid.size()) == m_rows &&
        !m_altGrid.empty() && static_cast<int>(m_altGrid[0].size()) == m_cols) {
        m_grid = std::move(m_altGrid);
    } else {
        clearGrid(m_grid, m_cols, m_rows);
    }
    m_cursorRow = std::clamp(m_savedRow, 0, m_rows - 1);
    m_cursorCol = std::clamp(m_savedCol, 0, m_cols - 1);
    m_mouseMode = 0;
    m_sgrMouse = false;
    m_appCursorKeys = false;
    m_inAltScreen = false;
}

// ============================================================================
// TerminalManager
// ============================================================================

TerminalManager::TerminalManager(QObject *parent)
    : QObject(parent)
{
    createTab(QStringLiteral("Shell"), {});
    createTab(QStringLiteral("Journal"), QStringLiteral("journalctl -f -n 40; exec /bin/bash -l"));
}

void TerminalManager::createTab(const QString &title, const QString &command) {
    auto tab = std::make_unique<TerminalTab>(title, command, m_cols, m_rows, this);
    TerminalTab *raw = tab.get();
    connect(raw, &TerminalTab::updated, this, [this, raw]() {
        if (activeTab() == raw) {
            emit activeTabContentChanged();
        }
    });
    m_tabs.push_back(std::move(tab));
    emit tabsChanged();
}

QVariantList TerminalManager::tabs() const {
    QVariantList list;
    list.reserve(static_cast<int>(m_tabs.size()));
    for (size_t i = 0; i < m_tabs.size(); ++i) {
        QVariantMap item;
        item.insert(QStringLiteral("title"), m_tabs[i]->title());
        item.insert(QStringLiteral("index"), static_cast<int>(i));
        item.insert(QStringLiteral("closable"), i >= 2);
        list.append(item);
    }
    return list;
}

TerminalTab *TerminalManager::activeTab() const {
    if (m_activeIndex < 0 || m_activeIndex >= static_cast<int>(m_tabs.size())) {
        return nullptr;
    }
    return m_tabs[m_activeIndex].get();
}

void TerminalManager::selectTab(int index) {
    if (index < 0 || index >= static_cast<int>(m_tabs.size()) || index == m_activeIndex) return;
    m_activeIndex = index;
    if (auto *tab = activeTab()) {
        tab->resize(m_cols, m_rows);
    }
    emit activeIndexChanged();
    emit activeTabContentChanged();
}

void TerminalManager::addTab() {
    if (static_cast<int>(m_tabs.size()) >= kMaxTabs) return;
    const QString label = (m_tabs.size() == 2)
        ? QStringLiteral("New shell")
        : QStringLiteral("Shell %1").arg(m_tabs.size() + 1);
    createTab(label, {});
    selectTab(static_cast<int>(m_tabs.size()) - 1);
}

void TerminalManager::closeTab(int index) {
    if (index < 2 || index >= static_cast<int>(m_tabs.size())) return;
    m_tabs.erase(m_tabs.begin() + index);
    if (m_activeIndex >= static_cast<int>(m_tabs.size())) {
        m_activeIndex = static_cast<int>(m_tabs.size()) - 1;
    }
    emit tabsChanged();
    emit activeIndexChanged();
    emit activeTabContentChanged();
}

void TerminalManager::increaseFont() {
    if (m_fontSize < 38) {
        m_fontSize += 4;
        emit fontSizeChanged();
    }
}

void TerminalManager::decreaseFont() {
    if (m_fontSize > 18) {
        m_fontSize -= 4;
        emit fontSizeChanged();
    }
}

void TerminalManager::toggleCtrl() {
    m_ctrlArmed = !m_ctrlArmed;
    emit modifiersChanged();
}

void TerminalManager::toggleAlt() {
    m_altArmed = !m_altArmed;
    emit modifiersChanged();
}

void TerminalManager::clearStickyModifiers() {
    if (m_ctrlArmed || m_altArmed) {
        m_ctrlArmed = false;
        m_altArmed = false;
        emit modifiersChanged();
    }
}

void TerminalManager::sendText(const QString &text) {
    auto *tab = activeTab();
    if (!tab || text.isEmpty()) return;

    QByteArray out;
    if (text.size() == 1 && (m_ctrlArmed || m_altArmed)) {
        const char ch = text[0].toLatin1();
        if (m_altArmed) {
            out.append('\x1b');
        }
        if (m_ctrlArmed) {
            if (ch >= 'a' && ch <= 'z') {
                out.append(static_cast<char>(ch - 'a' + 1));
            } else if (ch >= 'A' && ch <= 'Z') {
                out.append(static_cast<char>(ch - 'A' + 1));
            } else if (ch == '[' || ch == '3') {
                out.append('\x1b');
            } else if (ch == '\\' || ch == '4') {
                out.append('\x1c');
            } else if (ch == ']' || ch == '5') {
                out.append('\x1d');
            } else if (ch == ' ') {
                out.append('\x00');
            } else {
                out.append(text.toUtf8());
            }
        } else {
            out.append(text.toUtf8());
        }
        clearStickyModifiers();
    } else {
        out = text.toUtf8();
    }

    tab->writeBytes(out);
}

void TerminalManager::sendSpecialKey(const QString &keyName) {
    auto *tab = activeTab();
    if (!tab) return;

    QByteArray seq;
    if (keyName == QStringLiteral("Esc")) {
        seq = "\x1b";
    } else if (keyName == QStringLiteral("Tab")) {
        seq = "\t";
    } else if (keyName == QStringLiteral("Enter")) {
        seq = "\r";
    } else if (keyName == QStringLiteral("Backspace")) {
        seq = "\x7f";
    } else if (keyName == QStringLiteral("Up") || keyName == QStringLiteral("↑")) {
        seq = tab->appCursorKeys() ? "\x1bOA" : "\x1b[A";
    } else if (keyName == QStringLiteral("Down") || keyName == QStringLiteral("↓")) {
        seq = tab->appCursorKeys() ? "\x1bOB" : "\x1b[B";
    } else if (keyName == QStringLiteral("Right") || keyName == QStringLiteral("→")) {
        seq = tab->appCursorKeys() ? "\x1bOC" : "\x1b[C";
    } else if (keyName == QStringLiteral("Left") || keyName == QStringLiteral("←")) {
        seq = tab->appCursorKeys() ? "\x1bOD" : "\x1b[D";
    } else if (keyName == QStringLiteral("Home")) {
        seq = "\x1b[H";
    } else if (keyName == QStringLiteral("End")) {
        seq = "\x1b[F";
    } else if (keyName == QStringLiteral("PgUp")) {
        seq = "\x1b[5~";
    } else if (keyName == QStringLiteral("PgDn")) {
        seq = "\x1b[6~";
    } else if (keyName == QStringLiteral("Del")) {
        seq = "\x1b[3~";
    } else {
        sendText(keyName);
        return;
    }

    if (m_altArmed && seq != "\x1b") {
        seq.prepend('\x1b');
    }
    clearStickyModifiers();
    tab->writeBytes(seq);
}

void TerminalManager::sendQtKey(int qtKey, int qtModifiers, const QString &text) {
    auto *tab = activeTab();
    if (!tab) return;

    const bool ctrl = (qtModifiers & Qt::ControlModifier) || m_ctrlArmed;
    const bool alt = (qtModifiers & Qt::AltModifier) || m_altArmed;

    QByteArray seq;
    switch (qtKey) {
    case Qt::Key_Return:
    case Qt::Key_Enter:     seq = "\r"; break;
    case Qt::Key_Backspace: seq = "\x7f"; break;
    case Qt::Key_Tab:       seq = "\t"; break;
    case Qt::Key_Backtab:   seq = "\x1b[Z"; break;
    case Qt::Key_Escape:    seq = "\x1b"; break;
    case Qt::Key_Up:        seq = tab->appCursorKeys() ? "\x1bOA" : "\x1b[A"; break;
    case Qt::Key_Down:      seq = tab->appCursorKeys() ? "\x1bOB" : "\x1b[B"; break;
    case Qt::Key_Right:     seq = tab->appCursorKeys() ? "\x1bOC" : "\x1b[C"; break;
    case Qt::Key_Left:      seq = tab->appCursorKeys() ? "\x1bOD" : "\x1b[D"; break;
    case Qt::Key_Home:      seq = "\x1b[H"; break;
    case Qt::Key_End:       seq = "\x1b[F"; break;
    case Qt::Key_Delete:    seq = "\x1b[3~"; break;
    case Qt::Key_PageUp:    seq = "\x1b[5~"; break;
    case Qt::Key_PageDown:  seq = "\x1b[6~"; break;
    default:
        if (ctrl && qtKey >= Qt::Key_A && qtKey <= Qt::Key_Z) {
            seq.append(static_cast<char>(qtKey - Qt::Key_A + 1));
        } else if (!text.isEmpty()) {
            seq = text.toUtf8();
        }
        break;
    }

    if (seq.isEmpty()) return;
    if (alt && !seq.startsWith('\x1b')) {
        seq.prepend('\x1b');
    }
    clearStickyModifiers();
    tab->writeBytes(seq);
}

void TerminalManager::updateTerminalSize(int cols, int rows) {
    m_cols = std::max(20, cols);
    m_rows = std::max(4, rows);
    if (auto *tab = activeTab()) {
        tab->resize(m_cols, m_rows);
    }
}

// ============================================================================
// TerminalCanvas
// ============================================================================

TerminalCanvas::TerminalCanvas(QQuickItem *parent)
    : QQuickPaintedItem(parent)
{
    setAntialiasing(true);
    setRenderTarget(QQuickPaintedItem::Image);
    m_font.setFamilies({QStringLiteral("JetBrains Mono"), QStringLiteral("DejaVu Sans Mono"), QStringLiteral("monospace")});
    m_font.setStyleHint(QFont::Monospace);
    m_font.setPixelSize(m_fontSize);
    recalcGrid();
}

void TerminalCanvas::setManager(TerminalManager *mgr) {
    if (m_manager == mgr) return;
    if (m_manager) {
        disconnect(m_manager, nullptr, this, nullptr);
    }
    m_manager = mgr;
    if (m_manager) {
        connect(m_manager, &TerminalManager::activeTabContentChanged, this, [this]() { update(); });
        connect(m_manager, &TerminalManager::activeIndexChanged, this, [this]() {
            recalcGrid();
            update();
        });
        recalcGrid();
    }
    emit managerChanged();
    update();
}

void TerminalCanvas::setFontSize(int px) {
    px = std::clamp(px, 16, 42);
    if (m_fontSize == px) return;
    m_fontSize = px;
    m_font.setPixelSize(m_fontSize);
    recalcGrid();
    emit fontSizeChanged();
    update();
}

void TerminalCanvas::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) {
    QQuickPaintedItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size()) {
        recalcGrid();
        update();
    }
}

void TerminalCanvas::wheelEvent(QWheelEvent *event) {
    const int delta = event->angleDelta().y();
    if (delta != 0) {
        touchScroll(delta > 0 ? 3 : -3, event->position().x(), event->position().y());
        event->accept();
    }
}

void TerminalCanvas::scrollLines(int delta) {
    if (!m_manager) return;
    if (auto *tab = m_manager->activeTab()) {
        tab->scrollBy(delta);
    }
}

void TerminalCanvas::touchTap(qreal x, qreal y) {
    if (!m_manager) return;
    auto *tab = m_manager->activeTab();
    if (!tab || !tab->mouseTracking()) return;

    const int col = std::clamp(static_cast<int>(std::floor((x - kPadX) / m_charWidth)) + 1, 1, tab->cols());
    const int row = std::clamp(static_cast<int>(std::floor((y - kPadY) / m_lineHeight)) + 1, 1, tab->rows());
    tab->sendMouseEvent(0, true, col, row);
    tab->sendMouseEvent(0, false, col, row);
}

void TerminalCanvas::touchScroll(int lines, qreal x, qreal y) {
    if (!m_manager || lines == 0) return;
    auto *tab = m_manager->activeTab();
    if (!tab) return;

    if (!tab->inAltScreen()) {
        tab->scrollBy(lines);
        return;
    }

    const int count = std::min(5, std::abs(lines));
    if (tab->mouseTracking()) {
        const int col = std::clamp(static_cast<int>(std::floor((x - kPadX) / m_charWidth)) + 1, 1, tab->cols());
        const int row = std::clamp(static_cast<int>(std::floor((y - kPadY) / m_lineHeight)) + 1, 1, tab->rows());
        const int btn = (lines > 0) ? 64 : 65;
        for (int i = 0; i < count; ++i) {
            tab->sendMouseEvent(btn, true, col, row);
        }
    } else {
        const QByteArray seq = (lines > 0)
            ? (tab->appCursorKeys() ? QByteArray("\x1bOA") : QByteArray("\x1b[A"))
            : (tab->appCursorKeys() ? QByteArray("\x1bOB") : QByteArray("\x1b[B"));
        for (int i = 0; i < count; ++i) {
            tab->writeBytes(seq);
        }
    }
}

void TerminalCanvas::recalcGrid() {
    const QFontMetricsF fm(m_font);
    m_charWidth = std::max(8.0, fm.horizontalAdvance(QLatin1Char('M')));
    m_lineHeight = std::max(static_cast<qreal>(m_fontSize) * 1.48, fm.height() + 4.0);
    m_ascent = fm.ascent();

    const qreal availW = std::max(100.0, width() - 2.0 * kPadX);
    const qreal availH = std::max(60.0, height() - 2.0 * kPadY);
    const int cols = std::max(20, static_cast<int>(std::floor(availW / m_charWidth)));
    const int rows = std::max(4, static_cast<int>(std::floor(availH / m_lineHeight)));

    if (m_manager) {
        m_manager->updateTerminalSize(cols, rows);
    }
}

void TerminalCanvas::paint(QPainter *painter) {
    painter->fillRect(boundingRect(), kViewportBg);
    if (!m_manager) return;
    const TerminalTab *tab = m_manager->activeTab();
    if (!tab) return;

    painter->setRenderHint(QPainter::TextAntialiasing, true);
    QFont normalFont = m_font;
    QFont boldFont = m_font;
    boldFont.setWeight(QFont::DemiBold);

    const int rows = tab->rows();
    const int cols = tab->cols();
    const bool showCursor = tab->cursorVisible() && tab->scrollOffset() == 0;

    for (int r = 0; r < rows; ++r) {
        const TermRow &row = tab->visibleRow(r);
        const qreal yTop = kPadY + r * m_lineHeight;
        const qreal baseline = yTop + m_ascent + 2.0;

        // Paint non-default cell backgrounds
        for (int c = 0; c < cols && c < static_cast<int>(row.size()); ++c) {
            const TermCell &cell = row[c];
            const bool isCursor = showCursor && (r == tab->cursorRow()) && (c == tab->cursorCol());
            if (isCursor) {
                painter->fillRect(QRectF(kPadX + c * m_charWidth, yTop + 4.0,
                                         std::max(12.0, m_charWidth), m_fontSize + 4.0),
                                  kCursorAccent);
            } else if (cell.inverse) {
                painter->fillRect(QRectF(kPadX + c * m_charWidth, yTop, m_charWidth, m_lineHeight),
                                  cell.fg);
            } else if (cell.bg.isValid()) {
                painter->fillRect(QRectF(kPadX + c * m_charWidth, yTop, m_charWidth, m_lineHeight),
                                  cell.bg);
            }
        }

        // Batch contiguous characters with identical style for fast painting
        int c = 0;
        while (c < cols && c < static_cast<int>(row.size())) {
            const TermCell &first = row[c];
            if (first.ch == U' ' && !(showCursor && r == tab->cursorRow() && c == tab->cursorCol())) {
                ++c;
                continue;
            }
            const bool firstCursor = showCursor && (r == tab->cursorRow()) && (c == tab->cursorCol());
            const QColor fg = firstCursor
                ? kViewportBg
                : (first.inverse ? (first.bg.isValid() ? first.bg : kViewportBg) : first.fg);
            const bool bold = first.bold;

            QString run;
            const int startCol = c;
            while (c < cols && c < static_cast<int>(row.size())) {
                const TermCell &cur = row[c];
                const bool curCursor = showCursor && (r == tab->cursorRow()) && (c == tab->cursorCol());
                const QColor curFg = curCursor
                    ? kViewportBg
                    : (cur.inverse ? (cur.bg.isValid() ? cur.bg : kViewportBg) : cur.fg);
                if (curFg != fg || cur.bold != bold) {
                    break;
                }
                if (cur.ch <= 0xFFFF) {
                    run.append(QChar(static_cast<char16_t>(cur.ch)));
                } else {
                    const char32_t cp = cur.ch - 0x10000;
                    run.append(QChar(static_cast<char16_t>(0xD800 + (cp >> 10))));
                    run.append(QChar(static_cast<char16_t>(0xDC00 + (cp & 0x3FF))));
                }
                ++c;
            }

            if (!run.trimmed().isEmpty()) {
                painter->setFont(bold ? boldFont : normalFont);
                painter->setPen(fg);
                painter->drawText(QPointF(kPadX + startCol * m_charWidth, baseline), run);
            }
        }
    }

    // Subtle scrollback indicator pill in top-right when scrolled up
    if (tab->scrollOffset() > 0) {
        const QString badge = QStringLiteral("↑ %1 lines").arg(tab->scrollOffset());
        QFont badgeFont = m_font;
        badgeFont.setPixelSize(18);
        painter->setFont(badgeFont);
        const QFontMetricsF bfm(badgeFont);
        const qreal bw = bfm.horizontalAdvance(badge) + 24.0;
        const QRectF br(width() - bw - 20.0, 14.0, bw, 32.0);
        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor(QStringLiteral("#3B2D28")));
        painter->drawRoundedRect(br, 10.0, 10.0);
        painter->setPen(kCursorAccent);
        painter->drawText(br, Qt::AlignCenter, badge);
    }
}
