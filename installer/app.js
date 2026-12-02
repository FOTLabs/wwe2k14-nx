import { discFiles, folderFiles, validateGame, sha256, ZipWriter, FolderWriter } from './core.js';

const $ = (id) => document.getElementById(id);
const status = (text) => {
  $('status').textContent = text;
};
const gib = (n) => (n / 1024 ** 3).toFixed(2) + ' GB';

for (const id of ['source-iso', 'source-folder', 'source-update']) $(id).onchange = sourceChanged;
function sourceChanged() {
  $('iso-choice').hidden = !$('source-iso').checked;
  $('folder-choice').hidden = !$('source-folder').checked;
  $('update-choice').hidden = !$('source-update').checked;
}
sourceChanged();

if (!window.showDirectoryPicker) {
  $('create').disabled = true;
  status('This browser cannot write files. Use Chrome or Edge on a computer.');
}

async function json(path) {
  const response = await fetch(path, { cache: 'no-store' });
  if (!response.ok) throw Error('Cannot load ' + path);
  return response.json();
}

/** A file of the published release, checked against its SHA-256 from release.json. */
async function releaseFile(entry, what) {
  let response;
  try {
    response = await fetch(entry.url, { cache: 'no-store' });
  } catch {
    throw Error('Could not download the ' + what + '. Check the connection and try again.');
  }
  if (!response.ok) throw Error('Could not download the ' + what + ' (HTTP ' + response.status + ').');
  const blob = await response.blob();
  if ((await sha256(blob)) !== entry.sha256) throw Error('The ' + what + ' download is damaged. Try again.');
  return blob;
}

/** Where switch/wwe2k14-nx goes inside the picked folder: the card root, its switch folder or the game folder itself. */
function prefixFor(rootName, sdFolder) {
  const name = rootName.toLowerCase();
  if (name === sdFolder) return '';
  if (name === 'switch') return sdFolder + '/';
  return 'switch/' + sdFolder + '/';
}

async function gameFiles(game) {
  if ($('source-update').checked) return [];
  let files;
  if ($('source-iso').checked) {
    if (!$('iso').files.length) throw Error('Choose your disc image first.');
    status('Reading the disc image…');
    files = await discFiles($('iso').files[0]);
  } else {
    if (!$('folder').files.length) throw Error('Choose your extracted game folder first.');
    files = folderFiles($('folder').files);
  }
  status('Checking the game version…');
  return validateGame(files, game);
}

$('create').onclick = async () => {
  const asZip = $('output-zip').checked;
  let target;
  let zipStream;
  try {
    if (!$('source-update').checked && !$('iso').files.length && !$('folder').files.length)
      throw Error('Choose your game first.');
    // The picker must open while this click still counts as a user action, before anything is awaited.
    if (asZip) {
      target = await showSaveFilePicker({
        suggestedName: 'wwe2k14-nx.zip',
        types: [{ description: 'ZIP archive', accept: { 'application/zip': ['.zip'] } }],
      });
    } else {
      target = await showDirectoryPicker({ id: 'wwe2k14-nx-sd', mode: 'readwrite' });
    }
    $('create').disabled = true;

    const [game, release] = await Promise.all([json('./game.json'), json('./release.json')]);
    const files = await gameFiles(game);
    status('Downloading release ' + release.version + '…');
    const nro = await releaseFile(release.nro, 'NRO');
    const config = await releaseFile(release.config, 'settings file');
    const license = await releaseFile(release.license, 'license');
    const notices = await releaseFile(release.notices, 'notices');

    let writer;
    let prefix;
    if (asZip) {
      zipStream = await target.createWritable();
      writer = new ZipWriter(zipStream);
      prefix = 'switch/' + game.sdFolder + '/';
    } else {
      writer = new FolderWriter(target);
      prefix = prefixFor(target.name, game.sdFolder);
    }

    await writer.add(prefix + game.nroName, nro, null, true);
    // A settings file already on the card may hold the player's own changes: the folder output keeps it (a 1.0.0
    // sa2.toml too, which the NRO renames to wwe2k14.toml on its first start).
    const hasConfig = !asZip && ((await writer.exists(prefix + 'wwe2k14.toml')) || (await writer.exists(prefix + 'sa2.toml')));
    if (!hasConfig) await writer.add(prefix + 'wwe2k14.toml', config, null, true);
    await writer.add(prefix + 'LICENSE.txt', license, null, true);
    await writer.add(prefix + 'THIRD_PARTY_NOTICES.md', notices, null, true);

    const total = files.reduce((n, f) => n + f.blob.size, 0);
    let done = 0;
    let skipped = 0;
    for (const [i, f] of files.entries()) {
      const label = 'Copying ' + (i + 1) + ' / ' + files.length + ' (' + gib(done) + ' of ' + gib(total) + '): ';
      status(label + f.path);
      const wrote = await writer.add(prefix + 'game_root/' + f.path, f.blob, (n) =>
        status(label + f.path + ' ' + Math.floor((100 * n) / Math.max(1, f.blob.size)) + '%'),
      );
      if (wrote === false) skipped++;
      done += f.blob.size;
    }
    await writer.finish();
    if (zipStream) {
      status('Finishing the ZIP…');
      await zipStream.close();
      zipStream = null;
      status('Done. Extract wwe2k14-nx.zip to the root of your microSD card, then follow step 03.');
    } else {
      status(
        'Done.' +
          (skipped ? ' ' + skipped + ' game files were already complete and were kept.' : '') +
          ' Eject the card safely, then follow step 03.',
      );
    }
  } catch (error) {
    if (zipStream) await zipStream.abort().catch(() => {});
    status(error.name === 'AbortError' ? 'Cancelled.' : error.message);
  } finally {
    $('create').disabled = !window.showDirectoryPicker;
  }
};
