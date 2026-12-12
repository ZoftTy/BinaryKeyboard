const fs = require("fs");
const path = require("path");

const html = fs.readFileSync(path.join(__dirname, "index.html"), "utf8");
const match = html.match(/<script>([\s\S]*?)<\/script>/);
if (!match) {
  throw new Error("index.html 中没有找到内联脚本");
}

function createElement() {
  return {
    className: "",
    disabled: false,
    textContent: "",
    addEventListener() {},
    prepend() {},
  };
}

global.document = {
  getElementById: () => createElement(),
  createElement: () => createElement(),
};
global.navigator = { bluetooth: {} };

const tests = `
let captured = "";
log = (message) => { captured = message; };

const statusBytes = new Uint8Array(30);
statusBytes[0] = 2;
statusBytes[2] = 3;
statusBytes[4] = 0x34;
statusBytes[5] = 0x12;
statusBytes[11] = 0x57;
statusBytes[18] = 0x08;
statusBytes[20] = 2;
statusBytes[21] = 4;
statusBytes[22] = 3;
statusBytes[24] = 1;
statusBytes[26] = 90;

const decoded = decodeStatus(statusBytes);
if (
  decoded.dropped !== 0x1234 ||
  decoded.lastDisconnectReason !== 0x08 ||
  decoded.advRestoreFailures !== 2 ||
  decoded.hidTxBusy !== 3 ||
  decoded.hidTxFail !== 1 ||
  decoded.uptime !== 90 ||
  !decoded.flags.advertising ||
  !decoded.flags.beacon ||
  !decoded.flags.connected ||
  !decoded.flags.keyEvents
) {
  throw new Error("Status 解码失败");
}

let shortStatusRejected = false;
try {
  decodeStatus(new Uint8Array(12));
} catch {
  shortStatusRejected = true;
}
if (!shortStatusRejected) {
  throw new Error("过短的 Status 未被拒绝");
}

const deviceStatus = new Uint8Array(12);
deviceStatus[0] = 0x17;
deviceStatus[1] = 1;
deviceStatus[2] = 1;
deviceStatus[3] = 87;
deviceStatus[5] = 2;
deviceStatus[6] = 4;
deviceStatus[8] = 2;
deviceStatus[10] = 1;
showDeviceStatus(deviceStatus);
if (
  !captured.includes("battery=87%") ||
  !captured.includes("conn=1/1") ||
  !captured.includes("q=4")
) {
  throw new Error("DEVICE_STATUS 解码失败");
}

showKeyEvent(new Uint8Array([0x80, 0x02, 0x50, 0, 2, 0, 1]));
if (
  !captured.includes("KEY_EVENT FN1 FN 单击") ||
  !captured.includes("action=0x50") ||
  !captured.includes("layer=1")
) {
  throw new Error("KEY_EVENT 解码失败");
}

const original = new Uint8Array([1, 2, 7, 3, 0, 1, 1]);
const fragments = [original.slice(0, 4), original.slice(4)];
for (let i = 0; i < fragments.length; i++) {
  const chunk = fragments[i];
  handleEventPacket(new Uint8Array([
    1,
    0x10,
    original[2],
    5 + chunk.length,
    original[1],
    original.length,
    0,
    i,
    fragments.length,
    ...chunk,
  ]));
}
if (!captured.includes("0 -> 1")) {
  throw new Error("分片重组失败");
}
`;

new Function(match[1] + tests)();
console.log("BLE protocol tests passed");
