/*
 * netguard: 列表中的游戏/应用运行时, 关闭系统设置"连接到互联网";
 * 退出后恢复。网页控制台端口 10001。
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/sysctl.h>
#include <time.h>
#include <netinet/in.h>

#define WEB_PORT 10001
#ifndef DATA_DIR
#define DATA_DIR "/data"
#endif
#define LIST_PATH    DATA_DIR "/netguard.list"
#define KEY_PATH     DATA_DIR "/netguard.key"
#define RESTORE_PATH DATA_DIR "/netguard.restore"
#define LIST_SIZE    8192
#define GRACE_SEC    30     /* 离开前台超过该秒数才恢复联网 */

/* 候选注册表键 (NET_COMMON), 具体哪个对应系统开关需实机确认 */
static const struct { int key; const char *name; } keys[] = {
  {0x14190600, "net_flag"},
  {0x14190D00, "inet_flag"},
};
#define NKEYS 2

int sceRegMgrGetInt(int key, int *value);
int sceRegMgrSetInt(int key, int value);
int sceSystemServiceGetAppIdOfRunningBigApp(void);
int sceSystemServiceGetAppTitleId(int app_id, char *title_id);

typedef struct { char reserved[45]; char message[3075]; } notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static char list[LIST_SIZE];          /* 每行: 名称或TitleId | 备注 */
static char matched_note[256];        /* 命中记录的备注 */
static char cur_title[32];            /* 当前 TitleId */
static char cur_name[256];            /* 当前应用名称 */
static int  net_key;                  /* 用户选定的开关键, 0=未选 */
static int  old_value;                /* 关闭前的值 */
static int  blocking;
static int  reopen;                   /* 网络变化后重建监听套接字 */
static int  last_val[NKEYS];
static char history[1024];            /* 候选键的变化记录 */
static char last_error[128];
static long focus_app = -1;           /* 最近一次获得手柄焦点的 appId, -1=未知 */
static int  game_app = -1;            /* 运行中游戏的 appId */
static time_t away_since;             /* 离开前台的时刻, 0=未离开 */
static int  blocked_app = -1;         /* 触发断网的游戏 appId */
static volatile sig_atomic_t running = 1;

static void notify(const char *text) {
  notify_request_t req;
  memset(&req, 0, sizeof(req));
  snprintf(req.message, sizeof(req.message), "%s", text);
  sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
  puts(text);
}

/* ---------- 系统网络开关 ---------- */

static void watch_keys(void) {
  static int ready[NKEYS];

  for (int i = 0; i < NKEYS; i++) {
    int v = 0;
    if (sceRegMgrGetInt(keys[i].key, &v)) continue;
    if (ready[i] && v != last_val[i]) {
      size_t n = strlen(history);
      if (n > sizeof(history) - 96) { history[0] = 0; n = 0; }
      snprintf(history + n, sizeof(history) - n, "%s: %d -> %d\n",
               keys[i].name, last_val[i], v);
    }
    last_val[i] = v;
    ready[i] = 1;
  }
}

static int write_file(const char *path, const char *text) {
  char tmp[256];
  FILE *f;
  int bad;

  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  if (!(f = fopen(tmp, "w"))) return -1;
  bad = fputs(text, f) == EOF;
  if (fclose(f) || bad) return -1;
  return rename(tmp, path);
}

static int set_flag(int key, int value) {
  int rc = sceRegMgrSetInt(key, value);
  if (rc) snprintf(last_error, sizeof(last_error),
                   "写入网络开关失败: 0x%08x", (unsigned)rc);
  return rc;
}

/*
 * 从内核日志中取最后一条 SetControllerFocus(appId)。
 * 焦点不是游戏 (如主界面 0x00000007) 即视为游戏不在前台。
 * 日志被冲掉时沿用上次结果。
 */
static void update_focus(void) {
  static const char tag[] = "SetControllerFocus(";
  size_t size = 0;
  char *buf, *p, *last = NULL;

  if (sysctlbyname("kern.msgbuf", NULL, &size, NULL, 0) || !size) return;
  size += 4096;
  if (!(buf = malloc(size + 1))) return;
  if (!sysctlbyname("kern.msgbuf", buf, &size, NULL, 0)) {
    for (size_t i = 0; i < size; i++)
      if (!buf[i]) buf[i] = ' ';
    buf[size] = 0;
    for (p = buf; (p = strstr(p, tag)); p += sizeof(tag) - 1) last = p;
    if (last) {
      char *end;
      unsigned long v = strtoul(last + sizeof(tag) - 1, &end, 0);
      if (end != last + sizeof(tag) - 1 && *end == ')') focus_app = (long)(uint32_t)v;
    }
  }
  free(buf);
}

static void block_net(void) {
  char buf[64];
  int v = 0;

  if (!net_key || sceRegMgrGetInt(net_key, &v) || v == 0) return;

  /* 先记录原值, 异常退出后下次启动可恢复 */
  snprintf(buf, sizeof(buf), "%d %d\n", net_key, v);
  if (write_file(RESTORE_PATH, buf)) {
    snprintf(last_error, sizeof(last_error), "无法保存恢复信息, 未断网");
    return;
  }
  old_value = v;
  if (!set_flag(net_key, 0)) {
    blocking = 1;
    reopen = 1;
    char msg[640];
    snprintf(msg, sizeof(msg), "netguard: 已关闭\"连接到互联网\"\n%s %s",
             cur_name[0] ? cur_name : cur_title, matched_note);
    notify(msg);
  }
}

static void unblock_net(void) {
  if (!blocking || set_flag(net_key, old_value)) return;
  blocking = 0;
  reopen = 1;
  unlink(RESTORE_PATH);
  notify("netguard: 已开启\"连接到互联网\"");
}

/* 上次异常退出时恢复开关 */
static void recover(void) {
  FILE *f = fopen(RESTORE_PATH, "r");
  int key, v;

  if (!f) return;
  if (fscanf(f, "%d %d", &key, &v) == 2 &&
      (key == keys[0].key || key == keys[1].key) && !set_flag(key, v))
    unlink(RESTORE_PATH);
  fclose(f);
}

/* ---------- 前台应用 ---------- */

/* 在 param.json 的所有语言 titleName 中查找匹配项 */
static int name_matches(const char *title_id, const char *want) {
  static const char *fmt[] = {
    "/user/appmeta/%s/param.json",
    "/system_data/priv/appmeta/%s/param.json",
  };
  static char json[65536];
  int hit = 0;

  cur_name[0] = 0;
  for (int i = 0; i < 2 && !cur_name[0]; i++) {
    char path[128];
    FILE *f;
    size_t n;

    snprintf(path, sizeof(path), fmt[i], title_id);
    if (!(f = fopen(path, "rb"))) continue;
    n = fread(json, 1, sizeof(json) - 1, f);
    json[n] = 0;
    fclose(f);

    for (char *p = json; (p = strstr(p, "\"titleName\""));) {
      char name[256];
      size_t len = 0;

      p += strlen("\"titleName\"");
      p += strspn(p, " \t\r\n:");
      if (*p != '"') continue;
      for (p++; *p && *p != '"' && len < sizeof(name) - 1; p++) {
        if (*p == '\\' && p[1]) p++;
        name[len++] = *p;
      }
      name[len] = 0;
      if (!cur_name[0]) strcpy(cur_name, name);
      if (!strcasecmp(name, want)) hit = 1;
    }
  }
  return hit;
}

static char *trim(char *s) {
  char *e;
  s += strspn(s, " \t\r");
  e = s + strlen(s);
  while (e > s && strchr(" \t\r", e[-1])) *--e = 0;
  return s;
}

/* 逐行匹配列表, 命中则记录备注 */
static int list_matches(const char *title_id) {
  static char copy[LIST_SIZE];
  char *save = NULL;

  matched_note[0] = 0;
  name_matches(title_id, ""); /* 只为取得应用名称 */
  strcpy(copy, list);
  for (char *line = strtok_r(copy, "\n", &save); line;
       line = strtok_r(NULL, "\n", &save)) {
    char *note = strchr(line, '|');
    char *want;

    if (note) *note++ = 0;
    want = trim(line);
    if (!*want || *want == '!') continue; /* ! 开头 = 已禁用 */
    if (!strcasecmp(want, title_id) || name_matches(title_id, want)) {
      if (note) snprintf(matched_note, sizeof(matched_note), "%s", trim(note));
      return 1;
    }
  }
  return 0;
}

static void check_app(void) {
  int id = sceSystemServiceGetAppIdOfRunningBigApp();
  int want_block = 0;

  cur_title[0] = cur_name[0] = matched_note[0] = 0;
  game_app = id;
  update_focus();
  if (id >= 0 && !sceSystemServiceGetAppTitleId(id, cur_title))
    want_block = list_matches(cur_title);
  if (want_block && focus_app >= 0 && (uint32_t)focus_app != (uint32_t)id) {
    /* 不在前台: 仅当此游戏已断网且未超过宽限期时保持断开 */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (!away_since) away_since = now.tv_sec + 1;
    want_block = blocking && blocked_app == id &&
                 now.tv_sec + 1 - away_since <= GRACE_SEC;
  } else {
    away_since = 0;
  }

  if (want_block) {
    block_net(); /* 运行期间保持关闭 */
    if (blocking) blocked_app = id;
  } else {
    unblock_net(); /* 游戏退出、条目禁用或离开超时 */
  }
}

/* ---------- 配置与网页 ---------- */

static void load_config(void) {
  FILE *f = fopen(LIST_PATH, "r");
  if (f) {
    list[fread(list, 1, sizeof(list) - 1, f)] = 0;
    fclose(f);
  }
  if ((f = fopen(KEY_PATH, "r"))) {
    int k = 0;
    if (fscanf(f, "%d", &k) == 1 && (k == keys[0].key || k == keys[1].key))
      net_key = k;
    fclose(f);
  }
}

static int save_config(void) {
  char k[32];
  snprintf(k, sizeof(k), "%d\n", net_key);
  if (write_file(LIST_PATH, list)) return -1;
  return write_file(KEY_PATH, k);
}

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  c |= 32;
  return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

static void url_decode(const char *s, char *out, size_t size) {
  size_t n = 0;
  for (; *s && *s != '&' && n + 1 < size; s++) {
    int c = (unsigned char)*s;
    if (c == '+') c = ' ';
    else if (c == '%' && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
      c = hexval(s[1]) * 16 + hexval(s[2]);
      s += 2;
    }
    if (c >= 32 || c == '\n') out[n++] = (char)c;
  }
  out[n] = 0;
}

static void html_escape(const char *s, char *out, size_t size) {
  size_t n = 0;
  for (; *s && n + 8 < size; s++) {
    const char *r = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" :
                    *s == '>' ? "&gt;" : *s == '"' ? "&quot;" : NULL;
    if (r) n += (size_t)sprintf(out + n, "%s", r);
    else out[n++] = *s;
  }
  out[n] = 0;
}

static void respond(int fd, const char *status, const char *extra, const char *body) {
  char head[256];
  int n = snprintf(head, sizeof(head),
                   "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\n"
                   "Content-Length: %zu\r\nConnection: close\r\n%s\r\n",
                   status, strlen(body), extra);
  write(fd, head, (size_t)n);
  write(fd, body, strlen(body));
}

/* 列表表格: 提交前写回隐藏的 textarea, 每行 "[!]名称 | 备注" */
static const char script[] =
  "<script>"
  "var f=document.forms[0],t=f.list,rows=document.getElementById('rows');"
  "function sync(){t.value=Array.from(rows.children).map(function(r){"
  "var i=r.querySelectorAll('input'),n=i[1].value.replace(/[|]/g,'').trim();"
  "if(!n)return'';return(i[0].checked?'':'!')+n+' | '+i[2].value.trim()"
  "}).filter(Boolean).join('\\n')}"
  "function save(){sync();f.submit()}"
  "function add(on,n,m){var r=rows.insertRow(),c=document.createElement('input');"
  "c.type='checkbox';c.checked=!!on;c.onchange=function(){"
  "if(r.querySelectorAll('input')[1].value.trim())save()};"
  "r.insertCell().appendChild(c);"
  "var a=[n,m].map(function(v){var e=document.createElement('input');"
  "e.value=v;r.insertCell().appendChild(e);return e});"
  "var d=document.createElement('button');d.type='button';d.textContent='删除';"
  "d.onclick=function(){r.remove();save()};r.insertCell().appendChild(d);"
  "return a[0]}"
  "t.value.split('\\n').forEach(function(s){s=s.trim();if(!s)return;"
  "var on=s[0]!='!';if(!on)s=s.slice(1);var k=s.indexOf('|');"
  "add(on,(k<0?s:s.slice(0,k)).trim(),k<0?'':s.slice(k+1).trim())});"
  "f.onsubmit=sync;"
  "</script>";

static void send_page(int fd) {
  static char l[LIST_SIZE * 6], body[LIST_SIZE * 6 + 16384];
  char id[200], name[1600], note[1600], err[800], hist[6200], opts[512];
  size_t n = 0;

  html_escape(list, l, sizeof(l));
  html_escape(cur_title, id, sizeof(id));
  html_escape(cur_name, name, sizeof(name));
  html_escape(matched_note, note, sizeof(note));
  html_escape(last_error, err, sizeof(err));
  html_escape(history, hist, sizeof(hist));

  n += (size_t)snprintf(opts, sizeof(opts), "<option value=0>未选择(不断网)");
  for (int i = 0; i < NKEYS; i++)
    n += (size_t)snprintf(opts + n, sizeof(opts) - n,
                          "<option value=%d %s>%s (当前值 %d)", keys[i].key,
                          net_key == keys[i].key ? "selected" : "",
                          keys[i].name, last_val[i]);

  snprintf(body, sizeof(body),
    "<!doctype html><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>netguard</title><h2>netguard</h2>"
    "<p>当前应用: %s %s %s<p>游戏 appId: 0x%08x, 焦点 appId: 0x%08lx<p>%s"
    "<form method=post action=/save>"
    "<p>断网列表"
    "<textarea name=list hidden>\n%s</textarea>"
    "<table><thead><tr><th>启用<th>名称或TitleId<th>备注<th></thead>"
    "<tbody id=rows></tbody></table>"
    "<p><button type=button onclick='add(1,\"\",\"\").focus()'>添加一行</button>"
    "<p>网络开关键: <select name=key>%s</select> <button>保存</button></form>"
    "%s"
    "<p>开关键变化记录:<pre>%s</pre><p><a href=/>刷新</a>"
    "<form method=post action=/quit><button>恢复网络并退出程序</button></form>",
    id[0] ? id : "无", name, note, (unsigned)game_app,
    (unsigned long)(focus_app < 0 ? 0 : focus_app), err, l, opts, script, hist);
  respond(fd, "200 OK", "", body);
}

static void handle_client(int fd) {
  struct timeval tv = {2, 0};
  static char req[LIST_SIZE * 3 + 4096];
  size_t len = 0;
  char *body = NULL;

  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  while (len < sizeof(req) - 1) {
    ssize_t n = read(fd, req + len, sizeof(req) - 1 - len);
    char *cl;

    if (n <= 0) break;
    len += (size_t)n;
    req[len] = 0;
    if (!(body = strstr(req, "\r\n\r\n"))) continue;
    body += 4;
    cl = strcasestr(req, "Content-Length:");
    if (!cl || strlen(body) >= strtoul(cl + 15, NULL, 10)) break;
  }
  if (!len || !body) return;

  if (!strncmp(req, "POST /save ", 11)) {
    char *v = strstr(body, "list="), *k = strstr(body, "&key=");
    char *cl = strcasestr(req, "Content-Length:");

    /* 请求不完整时不覆盖已保存的列表 */
    if (!v || !k || !cl || strlen(body) < strtoul(cl + 15, NULL, 10)) {
      respond(fd, "400 Bad Request", "", "<meta charset=utf-8>内容过长或不完整");
      return;
    }
    int key = atoi(k + 5);
    unblock_net(); /* 换键前先用原键恢复 */
    if (!blocking)
      net_key = (key == keys[0].key || key == keys[1].key) ? key : 0;
    url_decode(v + 5, list, sizeof(list));
    last_error[0] = 0;
    if (save_config())
      snprintf(last_error, sizeof(last_error), "保存失败: %s", strerror(errno));
    check_app();
    respond(fd, "303 See Other", "Location: /\r\n", "");
  } else if (!strncmp(req, "POST /quit ", 11)) {
    running = 0;
    respond(fd, "200 OK", "", "<meta charset=utf-8>netguard 已退出");
  } else if (!strncmp(req, "GET / ", 6)) {
    send_page(fd);
  } else {
    respond(fd, "404 Not Found", "", "not found");
  }
}

static void on_signal(int sig) {
  (void)sig;
  running = 0;
}

static int open_server(void) {
  struct sockaddr_in addr;
  int fd, on = 1;

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(WEB_PORT);

  if ((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) return -1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 4)) {
    close(fd);
    return -1;
  }
  return fd;
}

int main(void) {
  int srv;

  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);

  if ((srv = open_server()) < 0) {
    notify("netguard: 无法监听 10001 端口 (是否已在运行?)");
    return 1;
  }

  load_config();
  recover();
  notify("netguard 已启动, 网页端口 10001");

  while (running) {
    struct timeval tv = {1, 0};
    fd_set set;

    watch_keys();
    check_app();
    if (reopen || srv < 0) { /* 网络开关变化后旧套接字可能失效 */
      if (srv >= 0) close(srv);
      srv = open_server();
      reopen = 0;
    }
    if (srv < 0) { sleep(1); continue; }

    FD_ZERO(&set);
    FD_SET(srv, &set);
    int r = select(srv + 1, &set, NULL, NULL, &tv);
    if (r > 0) {
      int fd = accept(srv, NULL, NULL);
      if (fd >= 0) {
        handle_client(fd);
        close(fd);
      } else {
        reopen = 1;
      }
    } else if (r < 0 && errno != EINTR) {
      reopen = 1;
    }
  }

  unblock_net();
  close(srv);
  notify("netguard 已退出");
  return 0;
}
