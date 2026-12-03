import React from 'react';
import { StyleSheet, Text, View } from 'react-native';
import { CamperStatus } from '../types/camper';

interface Props {
  status: CamperStatus | null;
}

function Tile({ label, value, sub }: { label: string; value: string; sub?: string }) {
  return (
    <View style={styles.tile}>
      <Text style={styles.tileLabel}>{label}</Text>
      <Text style={styles.tileValue}>{value}</Text>
      {sub ? <Text style={styles.tileSub}>{sub}</Text> : null}
    </View>
  );
}

export function TelemetryGrid({ status }: Props) {
  if (!status) {
    return (
      <View style={styles.emptyBox}>
        <Text style={styles.emptyText}>Warte auf Statusdaten vom LilyGO Board…</Text>
      </View>
    );
  }

  const batt2 =
    status.energy?.batt2_v != null
      ? `${status.energy.batt2_v.toFixed(1)} V`
      : '—';
  const soc2Sub =
    status.energy?.soc2_pct != null
      ? `${status.energy.soc2_pct}% · ${status.energy.shore_state ?? ''}`
      : 'Noch nicht gelesen';

  const campingVal = status.camping?.master_on ? 'Aktiv' : 'Aus';
  const campingSub =
    status.vehicle?.ignition_on === true
      ? 'Zündung AN'
      : status.vehicle?.ignition_on === false
        ? 'Zündung AUS'
        : 'Campingmodus';

  const bleAge =
    status.ble.last_poll_age_s != null
      ? `vor ${Math.floor(status.ble.last_poll_age_s / 60)}m`
      : 'nie';

  const boardBattV =
    status.board.batt_mv > 0
      ? `${(status.board.batt_mv / 1000).toFixed(2)} V${status.board.batt_pct != null ? ` (${status.board.batt_pct}%)` : ''}`
      : '—';
  const sig =
    status.board.rssi_dbm != null
      ? `${status.board.rssi_dbm} dBm`
      : status.board.rssi_csq === 99
        ? 'Kein LTE'
        : `CSQ ${status.board.rssi_csq}`;

  const tempVal =
    status.env?.temp_c != null ? `${status.env.temp_c.toFixed(1)} °C` : '—';
  const humPart =
    status.env?.humidity_pct != null ? `${status.env.humidity_pct.toFixed(0)} % rF` : 'Kein SHT4x';
  const frostHint =
    status.env?.temp_c != null && status.env.temp_c <= 0
      ? ' · Frost!'
      : status.env?.temp_c != null && status.env.temp_c <= 3
        ? ' · Frostgefahr'
        : '';

  return (
    <View style={styles.grid}>
      <Tile label="Innenraum (SHT4x)" value={tempVal} sub={`${humPart}${frostHint}`} />
      <Tile label="Zweitbatterie" value={batt2} sub={soc2Sub} />
      <Tile label="Campingmodus" value={campingVal} sub={campingSub} />
      <Tile
        label="BLE zum T7"
        value={
          status.ble.awaiting_passkey
            ? 'Passkey!'
            : status.ble.connected
              ? 'Verbunden'
              : status.ble.paired
                ? 'Gekoppelt'
                : 'Ungekoppelt'
        }
        sub={`Poll: ${status.ble.poll_interval_min}m · ${bleAge}`}
      />
      <Tile
        label="LilyGO & Modem"
        value={boardBattV}
        sub={`${status.transport.toUpperCase()} · ${sig}`}
      />
    </View>
  );
}

const styles = StyleSheet.create({
  grid: {
    flexDirection: 'row',
    flexWrap: 'wrap',
    gap: 10,
  },
  tile: {
    width: '48.4%',
    backgroundColor: '#161b22',
    borderRadius: 14,
    padding: 14,
    borderWidth: 1,
    borderColor: '#262f3d',
  },
  tileLabel: {
    color: '#8b949e',
    fontSize: 12,
  },
  tileValue: {
    color: '#f0f6fc',
    fontSize: 17,
    fontWeight: '700',
    marginTop: 4,
  },
  tileSub: {
    color: '#6e7681',
    fontSize: 11,
    marginTop: 3,
  },
  emptyBox: {
    backgroundColor: '#161b22',
    borderRadius: 14,
    padding: 18,
    borderWidth: 1,
    borderColor: '#262f3d',
    alignItems: 'center',
  },
  emptyText: {
    color: '#8b949e',
    fontSize: 13,
  },
});
