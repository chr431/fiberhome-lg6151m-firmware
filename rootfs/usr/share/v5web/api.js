/* The whole HTTP surface, in one place. No dependency, no build step.
 * Every call carries a timeout: a slow box surfaces as an error, never a
 * page hung on a fetch. Control writes park while the box's engine runs
 * (ADR-0034) and may legitimately take tens of seconds, so they get the
 * long budget; everything else answers or fails inside 15 s. */
const READ_TIMEOUT_MS = 15000;
const CONTROL_TIMEOUT_MS = 120000;

async function call(method, path, body, csrf, timeoutMs = READ_TIMEOUT_MS) {
  const headers = {};
  if (body !== undefined) headers["Content-Type"] = "application/json";
  if (csrf) headers["X-V5-CSRF"] = csrf;
  let res;
  try {
    const opts = {
      method,
      headers,
      credentials: "same-origin",
      body: body === undefined ? undefined : JSON.stringify(body),
    };
    if (typeof AbortSignal !== "undefined" && AbortSignal.timeout) {
      opts.signal = AbortSignal.timeout(timeoutMs);
    }
    res = await fetch(path, opts);
  } catch (err) {
    const code = err && err.name === "TimeoutError" ? "timeout" : "offline";
    return { status: 0, data: { schema: "v5.web.error.v1", error: { code, message: String(err) } } };
  }
  let data = null;
  if (res.status !== 204) {
    try {
      data = await res.json();
    } catch (err) {
      data = { schema: "v5.web.error.v1", error: { code: "bad_body", message: "not JSON" } };
    }
  }
  return { status: res.status, data };
}

export const api = {
  snapshot: () => call("GET", "/api/v1/snapshot"),
  facts: () => call("GET", "/api/v1/facts"),
  net: () => call("GET", "/api/v1/net"),
  dhcp: () => call("GET", "/api/v1/dhcp"),
  forwards: () => call("GET", "/api/v1/forwards"),
  config: () => call("GET", "/api/v1/config"),
  logs: (file, n) => call("GET", "/api/v1/logs?file=" + encodeURIComponent(file || "") + "&n=" + (n || 60)),
  incidents: (n) => call("GET", "/api/v1/incidents?n=" + (n || 40)),
  traffic: (range, by) =>
    call("GET", "/api/v1/traffic?range=" + encodeURIComponent(range) + "&by=" + encodeURIComponent(by)),
  doc: (src, verb) => call("GET", "/api/v1/doc?src=" + encodeURIComponent(src) + "&verb=" + encodeURIComponent(verb || "STATUS")),
  login: (password) => call("POST", "/api/v1/session", { password }),
  session: () => call("GET", "/api/v1/session"),
  changePassword: (current, next, csrf) =>
    call("POST", "/api/v1/password", { current, new: next }, csrf),
  logout: (csrf) => call("DELETE", "/api/v1/session", undefined, csrf),
  action: (unit, act, csrf) => call("POST", "/api/v1/services/" + encodeURIComponent(unit) + "/" + act, undefined, csrf),
  /* The control protocol (v5.control.v1): one view per domain, one document
   * per write, and the box's own answer in the same response. A write always
   * carries the CSRF header the shell already holds, and parks on the box
   * while the engine runs - hence the long budget. */
  controlView: (domain) => call("GET", "/api/v1/control/" + encodeURIComponent(domain)),
  controlSave: (domain, data, csrf) =>
    call("POST", "/api/v1/control/" + encodeURIComponent(domain),
      { schema: "v5.control.v1", version: 1, data }, csrf, CONTROL_TIMEOUT_MS),
  controlReset: (domain, csrf) =>
    call("DELETE", "/api/v1/control/" + encodeURIComponent(domain), undefined, csrf,
      CONTROL_TIMEOUT_MS),
  /* Keep a trial, or undo it now (ADR-0055). Keeping is one rename on the box
   * and answers at once; undoing answers 202 and a job restores. */
  controlConfirm: (domain, keep, csrf) =>
    call("POST", "/api/v1/control/" + encodeURIComponent(domain) + "/confirm",
      { keep: keep === true }, csrf, CONTROL_TIMEOUT_MS),
  forwardsSave: (doc, csrf) => call("POST", "/api/v1/forwards", doc, csrf, CONTROL_TIMEOUT_MS),
  /* The operator SSH keys: GET lists /data/v5/etc/authorized_keys, POST
   * replaces it (validated, 0600, staged into both dropbear paths). */
  sshKeys: () => call("GET", "/api/v1/ssh"),
  sshKeysSave: (keys, csrf) =>
    call("POST", "/api/v1/ssh", { schema: "v5.ssh.v1", keys }, csrf, CONTROL_TIMEOUT_MS),
  smsList: () => call("GET", "/api/v1/sms", undefined, undefined, CONTROL_TIMEOUT_MS),
  smsSend: (to, text, csrf) =>
    call("POST", "/api/v1/sms/send", { to, text }, csrf, CONTROL_TIMEOUT_MS),
  smsDelete: (indices, csrf) =>
    call("POST", "/api/v1/sms/delete", { indices }, csrf, CONTROL_TIMEOUT_MS),
  reboot: (csrf) => call("POST", "/api/v1/system/reboot", {}, csrf),
  render: (generation, csrf) => call("POST", "/api/v1/render", { generation, t_client_ms: Date.now() }, csrf),
};
