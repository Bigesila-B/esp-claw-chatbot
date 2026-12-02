import { For, Show, createEffect, createSignal, onCleanup, onMount } from 'solid-js';
import { currentLocale } from '../i18n';
import { appStatus } from '../state/config';
import { Banner } from './ui/Banner';
import { Button } from './ui/Button';

const release = 'https://github.com/LingCoreX-AI/LingTTS/releases/download/v0.2.0-rc2/';
const sdk = 'lingtts-sdk-0.2.0-rc2-community.tar.gz';
const voiceB = 'lingtts-voice-b-1.0.tar.gz';
const endpoint = '/api/lingtts';
const maxArchiveSize = 12 * 1024 * 1024;
const voices = [1, 2] as const;
const modelFiles = { 1: 'lingtts.bin', 2: 'lingtts_voice_b.bin' };
const dictionary = 'lingtts_fe.bin';

async function readAssets(file: File, wanted: Set<string>, assets: Map<string, Blob>) {
  if (file.size > maxArchiveSize) throw new Error('archive too large');
  const reader = file.stream().pipeThrough(new DecompressionStream('gzip')).getReader();
  const parts: Uint8Array<ArrayBuffer>[] = [];
  let total = 0;
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      total += value.byteLength;
      if (total > maxArchiveSize) throw new Error('archive too large');
      parts.push(value);
    }
  } finally {
    await reader.cancel();
  }
  const tar = new Uint8Array(await new Blob(parts).arrayBuffer());
  const decoder = new TextDecoder();
  for (let pos = 0; pos + 512 <= tar.length && tar[pos];) {
    const name = decoder.decode(tar.subarray(pos, pos + 100)).replace(/\0.*$/s, '').split('/').pop() ?? '';
    const octal = decoder.decode(tar.subarray(pos + 124, pos + 136)).replace(/\0.*$/s, '').trim();
    const size = /^[0-7]+$/.test(octal) ? parseInt(octal, 8) : NaN;
    const offset = pos + 512;
    if (!Number.isSafeInteger(size) || offset + size > tar.length) throw new Error('invalid tar');
    if ((tar[pos + 156] === 0 || tar[pos + 156] === 48) && wanted.has(name)) {
      assets.set(name, new Blob([tar.subarray(offset, offset + size)]));
    }
    pos = offset + Math.ceil(size / 512) * 512;
  }
}

export function LingTtsSettings(props: { onVoiceChange: (voice: number) => void }) {
  const zh = () => currentLocale() === 'zh-cn';
  const local = (cn: string, en: string) => zh() ? cn : en;
  const [installed, setInstalled] = createSignal<number>();
  const [selected, setSelected] = createSignal<(typeof voices)[number]>(1);
  const [submitting, setBusy] = createSignal(false);
  const [downloading, setDownloading] = createSignal(false);
  const [downloadError, setDownloadError] = createSignal(false);
  const busy = () => submitting() || downloading();
  const [error, setError] = createSignal('');
  const [copyMessage, setCopyMessage] = createSignal('');
  const hotspotIp = () => appStatus()?.ap_ip || '192.168.4.1';
  const useCopyLinks = () => window.location.hostname === hotspotIp() || appStatus()?.wifi_connected !== true;
  const label = (voice: number) => voice === 1 ? local('普通话女声 A', 'Mandarin voice A') : local('普通话女声 B', 'Mandarin voice B');
  let input: HTMLInputElement | undefined;

  const downloadLink = (name: () => string, file: string) => {
    const url = release + file;
    let address: HTMLInputElement | undefined;
    const copy = async () => {
      let copied = false;
      if (navigator.clipboard) {
        try { await navigator.clipboard.writeText(url); copied = true; }
        catch { /* Fall back to selection on the local HTTP page. */ }
      }
      if (!copied && address) {
        address.focus();
        address.select();
        try { copied = document.execCommand('copy'); }
        catch { /* Keep the address selected for manual copy. */ }
      }
      setCopyMessage(copied
        ? local('已复制下载地址。', 'Download address copied.')
        : local('地址已选中，可长按复制。', 'Address selected. Copy it using your browser.'));
    };
    return (
      <Show when={useCopyLinks()} fallback={<a href={url} target="_blank" rel="noreferrer">{local('下载', 'Download')} {name()}</a>}>
        <label class="block min-w-0 space-y-1">
          <span>{name()}</span>
          <input ref={address} class="w-full min-w-0" type="text" readOnly value={url} onFocus={e => e.currentTarget.select()} />
        </label>
        <Button size="sm" onClick={() => void copy()}>{local('复制下载地址', 'Copy download address')}</Button>
      </Show>
    );
  };

  const refresh = async () => {
    const response = await fetch(endpoint, { cache: 'no-store' });
    if (response.ok) {
      const { voice, downloading: active, download_error } = await response.json();
      if (voice === 0 || voice === 1 || voice === 2) {
        setInstalled(voice);
        props.onVoiceChange(voice);
      }
      setDownloading(active === true);
      setDownloadError(!!download_error);
    }
  };
  onMount(() => void refresh().catch(() => {}));
  createEffect(() => {
    if (!downloading()) return;
    const timer = setInterval(() => void refresh().catch(() => {}), 2000);
    onCleanup(() => clearInterval(timer));
  });

  const mutate = async (voice: string, body?: Blob, download = false) => {
    const response = await fetch(`${endpoint}?voice=${voice}${download ? '&download=1' : ''}`, {
      method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body,
    });
    if (!response.ok) throw new Error(await response.text());
    if (download) setDownloading(true);
    await refresh();
  };

  const download = async () => {
    if (busy() || installed()) return;
    setError('');
    setDownloadError(false);
    setBusy(true);
    try { await mutate(String(selected()), undefined, true); }
    catch (e) { if (!downloading()) setError((e as Error).message); }
    finally { setBusy(false); }
  };

  const install = async (files: FileList | null) => {
    if (!files?.length || busy() || installed()) return;
    setError('');
    setBusy(true);
    try {
      const voice = selected();
      const model = modelFiles[voice];
      const assets = new Map<string, Blob>();
      const wanted = new Set([model, dictionary]);
      try {
        for (const file of files) await readAssets(file, wanted, assets);
      } catch {
        throw new Error(local('无法读取压缩包，请选用官方 .tar.gz 文件和新版浏览器。', 'Use the official .tar.gz files and a current browser.'));
      }
      if (!assets.has(model) || !assets.has(dictionary)) {
        throw new Error(voice === 1 ? local('请选择官方 SDK 压缩包。', 'Select the official SDK archive.') :
          local('请选择女声 B 音色包和 SDK 压缩包，SDK 提供共用词典。', 'Select both the voice B and SDK archives. The SDK supplies the dictionary.'));
      }
      await mutate(String(voice), new Blob([assets.get(model)!, assets.get(dictionary)!]));
    } catch (e) {
      setError((e as Error).message);
    } finally {
      if (input) input.value = '';
      setBusy(false);
    }
  };

  const remove = async () => {
    if (busy() || !window.confirm(local('卸载当前离线音色？', 'Uninstall the current offline voice?'))) return;
    setError('');
    setBusy(true);
    try { await mutate('remove'); }
    catch (e) { setError((e as Error).message); }
    finally { await refresh().catch(() => {}); setBusy(false); }
  };

  return (
    <Show when={installed() !== undefined}>
      <div class="space-y-3 rounded-lg border border-[var(--color-border-subtle)] p-3 text-sm">
        <h4 class="m-0 font-medium">{local('离线语音 · LingTTS', 'Offline speech · LingTTS')}</h4>
        <p class="m-0 text-xs text-[var(--color-text-secondary)]">{installed()
          ? local(`已安装 ${label(installed()!)}。在「默认 TTS」选择 LingTTS 后，发送 /tts 你好 试听。更换离线音色前请先卸载。`, `${label(installed()!)} installed. Select LingTTS under Default TTS, then try /tts hello. Uninstall it to change the offline voice.`)
          : local('尚未安装。设备联网后可一键安装，会自动尝试加速源和 GitHub。', 'No voice installed. The device can install it over Wi-Fi using a download mirror or GitHub.')}</p>
        <div class="grid gap-2 sm:grid-cols-2">
          <For each={voices}>{voice => (
            <label class="flex min-h-11 items-center gap-2 rounded border border-[var(--color-border-subtle)] px-3">
              <input class="w-auto accent-[var(--color-accent)]" type="radio" name="lingtts-voice"
                checked={(installed() || selected()) === voice} disabled={busy() || !!installed()} onChange={() => setSelected(voice)} />
              {label(voice)}
            </label>
          )}</For>
        </div>
        <Show when={installed()} fallback={
          <>
            <Button size="sm" variant="primary" disabled={busy() || !appStatus()?.wifi_connected} onClick={() => void download()}>
              {local('设备下载并安装', 'Download and install on device')}
            </Button>
            <Show when={downloading()}>
              <p class="m-0 text-xs" role="status">{local('设备正在下载并校验音色，可以关闭此页。', 'The device is downloading and verifying the voice. You can close this page.')}</p>
            </Show>
            <Show when={!downloading() && !appStatus()?.wifi_connected}>
              <p class="m-0 text-xs">{local('请先让 ESP32 连上有网的 Wi-Fi，或从下方手动导入。', 'Connect the ESP32 to an internet-enabled Wi-Fi network, or import a file below.')}</p>
            </Show>
            <Banner kind="error" message={downloadError() && !submitting() && !downloading() ? local(
              '设备下载或校验失败。请检查设备网络后重试，也可以手动导入。',
              'Download or verification failed. Check the device network and retry, or import the archive manually.',
            ) : ''} />
            <p class="m-0 text-xs text-[var(--color-text-secondary)]">{selected() === 1
              ? local('女声 A 已包含在 SDK 包中。', 'Voice A is included in the SDK archive.')
              : local('女声 B 还需要 SDK 包中的共用词典。下载两个包，导入时一起选中。', 'Voice B uses the dictionary in the SDK. Download and select both archives.')}</p>
            <Show when={useCopyLinks()}>
              <p class="m-0 text-xs leading-relaxed text-[var(--color-text-secondary)]">{local(
                'ESP 热点用于管理设备。复制下载地址，用有网的 Wi-Fi 或手机流量在系统浏览器下载。下完重新连回 ESP 热点，在系统浏览器打开 http://' + hotspotIp() + '/ 后导入。',
                'The ESP hotspot is for device access. Copy the download address and use your browser on an internet connection. Then reconnect to the hotspot, open http://' + hotspotIp() + '/ in your browser and import the archive.',
              )}</p>
            </Show>
            <div classList={{ 'space-y-2': useCopyLinks(), 'flex flex-wrap items-center gap-3': !useCopyLinks() }}>
              {downloadLink(() => selected() === 1
                ? local('女声 A（SDK 包）', 'Voice A (SDK)')
                : local('SDK 包（共用词典）', 'SDK (dictionary)'), sdk)}
              <Show when={selected() === 2}>
                {downloadLink(() => local('女声 B 音色包', 'Voice B archive'), voiceB)}
              </Show>
            </div>
            <Show when={copyMessage()}><p class="m-0 text-xs" role="status">{copyMessage()}</p></Show>
            <div class="flex flex-wrap items-center gap-3">
              <Button size="sm" variant="primary" disabled={busy()} onClick={() => input?.click()}>
                {local('导入并安装', 'Import and install')}
              </Button>
              <input ref={input} type="file" class="hidden" multiple accept=".gz,.tgz" onChange={e => void install(e.currentTarget.files)} />
              <Show when={!useCopyLinks()}>
                <a class="text-xs" href="https://github.com/LingCoreX-AI/LingTTS/blob/main/licenses/LingTTS-Community-License-1.0.md" target="_blank" rel="noreferrer">
                  {local('LingTTS 社区许可', 'LingTTS community license')}
                </a>
              </Show>
            </div>
          </>
        }>
          <Button variant="danger-ghost" size="sm" disabled={busy()} onClick={() => void remove()}>
            {busy() ? local('正在卸载…', 'Uninstalling…') : local('卸载音色', 'Uninstall voice')}
          </Button>
        </Show>
        <Banner kind="error" message={error()} class="wrap-anywhere" />
      </div>
    </Show>
  );
}
