// SPDX-License-Identifier: GPL-2.0-or-later
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const context = vm.createContext({
    window: { location: 'http://127.0.0.1/transmission/web/' },
    $: { url: () => ({ param: () => undefined }) }
});
vm.runInContext(fs.readFileSync(process.argv[2], 'utf8'), context);

const fields = ['id', 'name', 'downloadedEver', 'uploadedEver', 'uploadRatio', 'percentDone', 'trackerStats'];
const trackers = [{ id: 260, announce: 'Peer Exchange', tier: 0 }];
const makeClient = (expectedFields, responses) => ({
    updateTorrents: context.TransmissionRemote.prototype.updateTorrents,
    sendRequest(request, receive) {
        const args = request.arguments;
        assert.equal(request.method, 'torrent-get');
        assert.equal(args.ids, 'recently-active');
        assert.deepEqual(Array.from(args.fields), expectedFields.shift());
        receive(responses.shift());
    }
});

const expectedFields = [
    fields,
    ['id', 'name', 'uploadRatio', 'percentDone', 'trackerStats'],
    ['id', 'name', 'percentDone', 'trackerStats'],
    ['id', 'name', 'trackerStats']
];
const failures = [
    { result: "A selected torrent's transfer totals are unavailable." },
    { result: "The selected torrent's share ratio is unavailable." },
    { result: "The selected torrent's exact wanted-file progress is unavailable." },
    { arguments: { torrents: [{ id: 37, name: 'Saved torrent', trackerStats: trackers }], removed: [19] } }
];
makeClient(expectedFields, failures).updateTorrents('recently-active', fields, (rows, removed) => {
    assert.deepEqual(removed, [19]);
    assert.deepEqual(rows, [{
        id: 37, name: 'Saved torrent', trackerStats: trackers,
        downloadedEver: null, uploadedEver: null, uploadRatio: null, percentDone: null
    }]);
});
assert.deepEqual(expectedFields, []);
assert.deepEqual(failures, []);

const known = { id: 37, name: 'Saved torrent', downloadedEver: 4096, uploadedEver: 512, uploadRatio: 0.125, percentDone: 0.25,
    trackerStats: trackers };
makeClient([fields], [{ arguments: { torrents: [known] } }])
    .updateTorrents('recently-active', fields, rows => assert.deepEqual(rows, [known]));
