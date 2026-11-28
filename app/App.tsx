import React, { useEffect, useRef, useState } from 'react';
import { Pressable, ScrollView, StyleSheet, Text, TextInput, View } from 'react-native';
import AsyncStorage from '@react-native-async-storage/async-storage';
import { StatusBar } from 'expo-status-bar';
import { SafeAreaProvider, SafeAreaView } from 'react-native-safe-area-context';
import { AirHeaterCard } from './src/components/AirHeaterCard';
import { SettingsModal } from './src/components/SettingsModal';
import { TelemetryGrid } from './src/components/TelemetryGrid';
import { MqttWsClient } from './src/services/mqttWsClient';
import {
  BrokerConfig,
  CamperStatus,
  CommandResult,
  ConnectionState,
} from './src/types/camper';

const CONFIG_STORAGE_KEY = 'bca_broker_config_v1';

const DEMO_STATUS: CamperStatus = {
  uptime_s: 420,
  transport: 'demo',
  board: {
    model: 'LilyGO T-SIM7080G-S3-Standard (H795)',
    batt_mv: 4160,
    batt_pct: 94,
    modem_ready: true,
    modem_model: 'SIMCOM_SIM7080',
    sim_ready: false,
    sim_state: 'DEMO',
    rssi_csq: 21,
    gnss_on: false,
  },
  ble: {
    paired: true,
    connected: false,
    status: 'ready',
    last_poll_age_s: 180,
    poll_interval_min: 15,
  },
  airheater: {
    installed: true,
    running: false,
    level: 5,
    running_time_min: 30,
    error_code: 0,
  },
  energy: {
    batt2_v: 12.9,
    soc2_pct: 80,
    shore_state: 'inactive',
  },
  camping: {
    master_on: false,
  },
  vehicle: {
    ignition_on: false,
  },
};

export default function App() {
  const [config, setConfig] = useState<BrokerConfig>({
    url: 'wss://<dein-tailscale-node>.ts.net',
    username: 'app',
    password: '',
    vanId: 't7',
    demoMode: true,
  });
  const [configLoaded, setConfigLoaded] = useState(false);

  useEffect(() => {
    AsyncStorage.getItem(CONFIG_STORAGE_KEY)
      .then((raw) => {
        if (raw) {
          try {
            setConfig(JSON.parse(raw) as BrokerConfig);
          } catch {
            // ignore corrupted storage
          }
        }
      })
      .finally(() => setConfigLoaded(true));
  }, []);

  const [connState, setConnState] = useState<ConnectionState>('disconnected');
  const [availability, setAvailability] = useState<'online' | 'offline'>('offline');
  const [status, setStatus] = useState<CamperStatus | null>(DEMO_STATUS);
  const [banner, setBanner] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [settingsOpen, setSettingsOpen] = useState(false);
  const [passkeyInput, setPasskeyInput] = useState('');

  const clientRef = useRef<MqttWsClient | null>(null);

  useEffect(() => {
    if (!configLoaded) return;
    clientRef.current?.disconnect();
    clientRef.current = null;

    if (config.demoMode) {
      setConnState('connected');
      setAvailability('online');
      setStatus((prev) => prev ?? DEMO_STATUS);
      setBanner('Demo-Modus aktiv — oben rechts unter "Setup" deinen Broker verbinden.');
      return;
    }

    setConnState('connecting');
    setBanner(null);

    const prefix = `calicamper/${config.vanId}`;
    const client = new MqttWsClient({
      url: config.url,
      username: config.username || undefined,
      password: config.password || undefined,
      onConnect: () => {
        setConnState('connected');
        client.subscribe(`${prefix}/availability`);
        client.subscribe(`${prefix}/status`);
        client.subscribe(`${prefix}/cmd_result`);
      },
      onDisconnect: (reason) => {
        setConnState('disconnected');
        setBanner(`Getrennt (${reason ?? 'unbekannt'})`);
      },
      onError: (err) => {
        setConnState('error');
        setBanner(err);
      },
      onMessage: (topic, payload) => {
        if (topic === `${prefix}/availability`) {
          setAvailability(payload.trim() === 'online' ? 'online' : 'offline');
        } else if (topic === `${prefix}/status`) {
          try {
            setStatus(JSON.parse(payload) as CamperStatus);
          } catch {
            // ignore malformed JSON
          }
        } else if (topic === `${prefix}/cmd_result`) {
          setBusy(false);
          try {
            const res = JSON.parse(payload) as CommandResult;
            setBanner(
              res.applied
                ? `Bestätigt: ${res.reason}`
                : `Abgelehnt: ${res.reason}`
            );
          } catch {
            // ignore
          }
        }
      },
    });

    clientRef.current = client;
    client.connect();

    return () => {
      client.disconnect();
    };
  }, [config, configLoaded]);

  const sendCommand = (fn: string, cmd: string, value: string | number) => {
    if (config.demoMode) {
      setBusy(true);
      setTimeout(() => {
        setStatus((prev) => {
          const cur = prev ?? DEMO_STATUS;
          if (fn === 'airheater' && cmd === 'power') {
            return { ...cur, airheater: { ...cur.airheater, running: value === 'on' } };
          }
          if (fn === 'airheater' && cmd === 'level' && typeof value === 'number') {
            return { ...cur, airheater: { ...cur.airheater, level: value } };
          }
          if (fn === 'airheater' && cmd === 'runtime' && typeof value === 'number') {
            return { ...cur, airheater: { ...cur.airheater, running_time_min: value } };
          }
          return cur;
        });
        setBanner(`Demo: ${fn}.${cmd} = ${value}`);
        setBusy(false);
      }, 300);
      return;
    }

    if (!clientRef.current || connState !== 'connected') {
      setBanner('Keine Verbindung zum MQTT-Broker.');
      return;
    }

    const reqId = `${Date.now()}`;
    setBusy(true);
    clientRef.current.publish(
      `calicamper/${config.vanId}/cmd`,
      JSON.stringify({ id: reqId, fn, cmd, value })
    );
    setTimeout(() => setBusy(false), 18000);
  };

  const heater = status?.airheater ?? DEMO_STATUS.airheater;
  const awaitingPasskey = Boolean(status?.ble.awaiting_passkey);
  const needsPairing = !config.demoMode && status != null && !status.ble.paired;

  return (
    <SafeAreaProvider>
      <SafeAreaView style={styles.root}>
        <StatusBar style="light" />
        <ScrollView contentContainerStyle={styles.content}>
          <View style={styles.topBar}>
            <View>
              <Text style={styles.appTitle}>VW California {config.vanId.toUpperCase()}</Text>
              <Text style={styles.connSubtitle}>
                Broker: {connState} · Board: {availability}
              </Text>
            </View>
            <Pressable style={styles.settingsBtn} onPress={() => setSettingsOpen(true)}>
              <Text style={styles.settingsBtnText}>Setup</Text>
            </Pressable>
          </View>

          {banner ? (
            <View style={styles.banner}>
              <Text style={styles.bannerText}>{banner}</Text>
            </View>
          ) : null}

          {awaitingPasskey && (
            <View style={styles.pairCard}>
              <Text style={styles.pairTitle}>6-stelligen Passkey vom Bus-Display eingeben</Text>
              <View style={styles.pairRow}>
                <TextInput
                  style={styles.passkeyInput}
                  value={passkeyInput}
                  onChangeText={setPasskeyInput}
                  keyboardType="number-pad"
                  maxLength={6}
                  placeholder="123456"
                  placeholderTextColor="#6e7681"
                />
                <Pressable
                  style={styles.pairBtn}
                  onPress={() => {
                    if (passkeyInput.length === 6) {
                      sendCommand('ble', 'passkey', passkeyInput);
                      setPasskeyInput('');
                    }
                  }}
                >
                  <Text style={styles.pairBtnText}>Senden</Text>
                </Pressable>
              </View>
            </View>
          )}

          {needsPairing && !awaitingPasskey && (
            <View style={styles.pairCard}>
              <Text style={styles.pairTitle}>LilyGO mit VW California T7 koppeln</Text>
              <Text style={styles.pairSub}>
                Am Camper-Display „Bluetooth → Gerät verbinden“ starten und dann hier tippen:
              </Text>
              <Pressable
                style={styles.pairBtn}
                onPress={() => sendCommand('ble', 'pair', 'start')}
              >
                <Text style={styles.pairBtnText}>BLE-Kopplung starten</Text>
              </Pressable>
            </View>
          )}

          <AirHeaterCard
            heater={heater}
            blePaired={status?.ble.paired ?? false}
            demoMode={config.demoMode}
            busy={busy}
            onTogglePower={(on) => sendCommand('airheater', 'power', on ? 'on' : 'off')}
            onChangeLevel={(lvl) => sendCommand('airheater', 'level', lvl)}
            onChangeRuntime={(min) => sendCommand('airheater', 'runtime', min)}
          />

          <TelemetryGrid status={status} />

          <View style={styles.actionRow}>
            <Pressable
              style={[styles.secondaryBtn, { flex: 1 }]}
              onPress={() => sendCommand('ble', 'poll', 'now')}
            >
              <Text style={styles.secondaryBtnText}>Bus jetzt abfragen</Text>
            </Pressable>
            <Pressable
              style={[styles.secondaryBtn, { flex: 1 }]}
              onPress={() => sendCommand('board', 'ping', 'now')}
            >
              <Text style={styles.secondaryBtnText}>Board Ping</Text>
            </Pressable>
          </View>
        </ScrollView>

        <SettingsModal
          visible={settingsOpen}
          config={config}
          onClose={() => setSettingsOpen(false)}
          onSave={(next) => {
            setConfig(next);
            AsyncStorage.setItem(CONFIG_STORAGE_KEY, JSON.stringify(next)).catch(() => {});
            setSettingsOpen(false);
          }}
        />
      </SafeAreaView>
    </SafeAreaProvider>
  );
}

const styles = StyleSheet.create({
  root: {
    flex: 1,
    backgroundColor: '#0d1117',
  },
  content: {
    padding: 16,
    gap: 14,
  },
  topBar: {
    flexDirection: 'row',
    justifyContent: 'space-between',
    alignItems: 'center',
  },
  appTitle: {
    color: '#f0f6fc',
    fontSize: 24,
    fontWeight: '800',
  },
  connSubtitle: {
    color: '#8b949e',
    fontSize: 12,
    marginTop: 2,
  },
  settingsBtn: {
    backgroundColor: '#21262d',
    paddingHorizontal: 14,
    paddingVertical: 8,
    borderRadius: 10,
    borderWidth: 1,
    borderColor: '#30363d',
  },
  settingsBtnText: {
    color: '#f0f6fc',
    fontWeight: '600',
    fontSize: 13,
  },
  banner: {
    backgroundColor: '#162436',
    borderRadius: 12,
    padding: 11,
    borderWidth: 1,
    borderColor: '#1f4b7a',
  },
  bannerText: {
    color: '#93c5fd',
    fontSize: 12,
  },
  pairCard: {
    backgroundColor: '#1a2332',
    borderRadius: 16,
    padding: 16,
    borderWidth: 1,
    borderColor: '#2b4c7e',
    gap: 10,
  },
  pairTitle: {
    color: '#f0f6fc',
    fontSize: 15,
    fontWeight: '700',
  },
  pairSub: {
    color: '#9fb3c8',
    fontSize: 12,
    lineHeight: 17,
  },
  pairRow: {
    flexDirection: 'row',
    gap: 10,
  },
  passkeyInput: {
    flex: 1,
    backgroundColor: '#0d1117',
    color: '#f0f6fc',
    borderRadius: 10,
    paddingHorizontal: 14,
    paddingVertical: 10,
    fontSize: 18,
    letterSpacing: 4,
    fontWeight: '700',
    borderWidth: 1,
    borderColor: '#30363d',
  },
  pairBtn: {
    backgroundColor: '#2563eb',
    borderRadius: 10,
    paddingHorizontal: 18,
    paddingVertical: 12,
    alignItems: 'center',
    justifyContent: 'center',
  },
  pairBtnText: {
    color: '#ffffff',
    fontWeight: '700',
    fontSize: 14,
  },
  actionRow: {
    flexDirection: 'row',
    gap: 10,
  },
  secondaryBtn: {
    backgroundColor: '#21262d',
    borderRadius: 12,
    paddingVertical: 13,
    alignItems: 'center',
    borderWidth: 1,
    borderColor: '#30363d',
  },
  secondaryBtnText: {
    color: '#c9d1d9',
    fontWeight: '600',
    fontSize: 13,
  },
});
