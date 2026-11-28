import React, { useEffect, useState } from 'react';
import { Modal, Pressable, StyleSheet, Switch, Text, TextInput, View } from 'react-native';
import { BrokerConfig } from '../types/camper';

interface Props {
  visible: boolean;
  config: BrokerConfig;
  onClose: () => void;
  onSave: (cfg: BrokerConfig) => void;
}

export function SettingsModal({ visible, config, onClose, onSave }: Props) {
  const [url, setUrl] = useState(config.url);
  const [username, setUsername] = useState(config.username);
  const [password, setPassword] = useState(config.password);
  const [vanId, setVanId] = useState(config.vanId);
  const [demoMode, setDemoMode] = useState(config.demoMode);

  useEffect(() => {
    if (visible) {
      setUrl(config.url);
      setUsername(config.username);
      setPassword(config.password);
      setVanId(config.vanId);
      setDemoMode(config.demoMode);
    }
  }, [visible, config]);

  return (
    <Modal visible={visible} animationType="slide" transparent>
      <View style={styles.backdrop}>
        <View style={styles.sheet}>
          <Text style={styles.title}>Verbindung & Broker</Text>

          <View style={styles.row}>
            <Text style={styles.label}>Demo-Modus (ohne Broker testen)</Text>
            <Switch value={demoMode} onValueChange={setDemoMode} />
          </View>

          <Text style={styles.label}>Mosquitto WebSocket URL</Text>
          <TextInput
            style={styles.input}
            value={url}
            onChangeText={setUrl}
            autoCapitalize="none"
            autoCorrect={false}
            placeholder="wss://macmini.tailnet.ts.net"
            placeholderTextColor="#6e7681"
          />

          <Text style={styles.label}>Van ID</Text>
          <TextInput
            style={styles.input}
            value={vanId}
            onChangeText={setVanId}
            autoCapitalize="none"
            placeholder="t7"
            placeholderTextColor="#6e7681"
          />

          <Text style={styles.label}>MQTT Benutzer</Text>
          <TextInput
            style={styles.input}
            value={username}
            onChangeText={setUsername}
            autoCapitalize="none"
            placeholder="app"
            placeholderTextColor="#6e7681"
          />

          <Text style={styles.label}>MQTT Passwort</Text>
          <TextInput
            style={styles.input}
            value={password}
            onChangeText={setPassword}
            secureTextEntry
            placeholder="••••••••"
            placeholderTextColor="#6e7681"
          />

          <View style={styles.actions}>
            <Pressable style={[styles.btn, styles.btnCancel]} onPress={onClose}>
              <Text style={styles.btnText}>Abbrechen</Text>
            </Pressable>
            <Pressable
              style={[styles.btn, styles.btnSave]}
              onPress={() => onSave({ url, username, password, vanId: vanId || 't7', demoMode })}
            >
              <Text style={styles.btnText}>Speichern</Text>
            </Pressable>
          </View>
        </View>
      </View>
    </Modal>
  );
}

const styles = StyleSheet.create({
  backdrop: {
    flex: 1,
    backgroundColor: 'rgba(0,0,0,0.65)',
    justifyContent: 'flex-end',
  },
  sheet: {
    backgroundColor: '#161b22',
    borderTopLeftRadius: 22,
    borderTopRightRadius: 22,
    padding: 20,
    gap: 10,
    borderTopWidth: 1,
    borderColor: '#30363d',
  },
  title: {
    color: '#f0f6fc',
    fontSize: 18,
    fontWeight: '700',
    marginBottom: 4,
  },
  row: {
    flexDirection: 'row',
    alignItems: 'center',
    justifyContent: 'space-between',
    marginVertical: 4,
  },
  label: {
    color: '#8b949e',
    fontSize: 13,
  },
  input: {
    backgroundColor: '#0d1117',
    color: '#f0f6fc',
    borderRadius: 10,
    paddingHorizontal: 12,
    paddingVertical: 10,
    borderWidth: 1,
    borderColor: '#30363d',
  },
  actions: {
    flexDirection: 'row',
    gap: 10,
    marginTop: 12,
  },
  btn: {
    flex: 1,
    paddingVertical: 13,
    borderRadius: 12,
    alignItems: 'center',
  },
  btnCancel: {
    backgroundColor: '#21262d',
  },
  btnSave: {
    backgroundColor: '#2563eb',
  },
  btnText: {
    color: '#ffffff',
    fontWeight: '700',
  },
});
