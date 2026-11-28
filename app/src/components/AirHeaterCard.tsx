import React from 'react';
import { Pressable, StyleSheet, Text, View } from 'react-native';
import { AirHeaterStatus } from '../types/camper';

interface Props {
  heater: AirHeaterStatus;
  blePaired: boolean;
  demoMode: boolean;
  busy: boolean;
  onTogglePower: (turnOn: boolean) => void;
  onChangeLevel: (level: number) => void;
  onChangeRuntime: (minutes: number) => void;
}

export function AirHeaterCard({
  heater,
  blePaired,
  demoMode,
  busy,
  onTogglePower,
  onChangeLevel,
  onChangeRuntime,
}: Props) {
  const canActuate = demoMode || blePaired;
  const blockedByError = heater.error_code === 5; // Engine running or water heater active

  return (
    <View style={styles.card}>
      <View style={styles.headerRow}>
        <View>
          <Text style={styles.title}>Luftstandheizung</Text>
          <Text style={styles.subtitle}>
            {heater.running
              ? `Aktiv · Stufe ${heater.level === 10 ? 'HI' : heater.level} · ${heater.running_time_min} min`
              : 'Ausgeschaltet'}
          </Text>
        </View>
        <View style={[styles.badge, heater.running ? styles.badgeOn : styles.badgeOff]}>
          <Text style={styles.badgeText}>{heater.running ? 'HEIZT' : 'AUS'}</Text>
        </View>
      </View>

      {!canActuate && (
        <View style={styles.notice}>
          <Text style={styles.noticeText}>
            BLE noch nicht mit dem VW California T7 gekoppelt (Phase 2). Kommandos werden ehrlich abgelehnt.
          </Text>
        </View>
      )}

      {blockedByError && (
        <View style={[styles.notice, styles.errorNotice]}>
          <Text style={styles.noticeText}>
            Sofortheizen aktuell nicht möglich (Motor läuft oder Wasserzusatzheizung aktiv).
          </Text>
        </View>
      )}

      <Pressable
        disabled={busy || (blockedByError && !heater.running)}
        onPress={() => onTogglePower(!heater.running)}
        style={({ pressed }) => [
          styles.powerButton,
          heater.running ? styles.powerButtonActive : styles.powerButtonIdle,
          (busy || pressed) && styles.pressed,
        ]}
      >
        <Text style={styles.powerButtonText}>
          {busy
            ? 'Sende an Bus…'
            : heater.running
              ? 'Sofortheizen ausschalten'
              : 'Sofortheizen starten'}
        </Text>
      </Pressable>

      <View style={styles.controlRow}>
        <View style={styles.controlBlock}>
          <Text style={styles.label}>Heizstufe</Text>
          <View style={styles.stepper}>
            <Pressable
              style={styles.stepBtn}
              disabled={busy || heater.level <= 1}
              onPress={() => onChangeLevel(Math.max(1, heater.level - 1))}
            >
              <Text style={styles.stepBtnText}>−</Text>
            </Pressable>
            <Text style={styles.stepValue}>{heater.level === 10 ? 'HI' : heater.level}</Text>
            <Pressable
              style={styles.stepBtn}
              disabled={busy || heater.level >= 10}
              onPress={() => onChangeLevel(Math.min(10, heater.level + 1))}
            >
              <Text style={styles.stepBtnText}>+</Text>
            </Pressable>
          </View>
        </View>

        <View style={styles.controlBlock}>
          <Text style={styles.label}>Laufzeit</Text>
          <View style={styles.stepper}>
            <Pressable
              style={styles.stepBtn}
              disabled={busy || heater.running_time_min <= 10}
              onPress={() => onChangeRuntime(Math.max(10, heater.running_time_min - 10))}
            >
              <Text style={styles.stepBtnText}>−</Text>
            </Pressable>
            <Text style={styles.stepValue}>{heater.running_time_min}m</Text>
            <Pressable
              style={styles.stepBtn}
              disabled={busy || heater.running_time_min >= 120}
              onPress={() => onChangeRuntime(Math.min(120, heater.running_time_min + 10))}
            >
              <Text style={styles.stepBtnText}>+</Text>
            </Pressable>
          </View>
        </View>
      </View>
    </View>
  );
}

const styles = StyleSheet.create({
  card: {
    backgroundColor: '#161b22',
    borderRadius: 18,
    padding: 18,
    borderWidth: 1,
    borderColor: '#262f3d',
    gap: 14,
  },
  headerRow: {
    flexDirection: 'row',
    justifyContent: 'space-between',
    alignItems: 'center',
  },
  title: {
    color: '#f0f6fc',
    fontSize: 20,
    fontWeight: '700',
  },
  subtitle: {
    color: '#8b949e',
    fontSize: 13,
    marginTop: 2,
  },
  badge: {
    paddingHorizontal: 10,
    paddingVertical: 4,
    borderRadius: 999,
  },
  badgeOn: {
    backgroundColor: '#f97316',
  },
  badgeOff: {
    backgroundColor: '#30363d',
  },
  badgeText: {
    color: '#ffffff',
    fontSize: 11,
    fontWeight: '700',
    letterSpacing: 0.6,
  },
  notice: {
    backgroundColor: '#2d2312',
    borderRadius: 10,
    padding: 10,
    borderWidth: 1,
    borderColor: '#7c5814',
  },
  errorNotice: {
    backgroundColor: '#331518',
    borderColor: '#8e242c',
  },
  noticeText: {
    color: '#f0c975',
    fontSize: 12,
    lineHeight: 17,
  },
  powerButton: {
    borderRadius: 14,
    paddingVertical: 15,
    alignItems: 'center',
  },
  powerButtonIdle: {
    backgroundColor: '#ea580c',
  },
  powerButtonActive: {
    backgroundColor: '#dc2626',
  },
  powerButtonText: {
    color: '#ffffff',
    fontSize: 16,
    fontWeight: '700',
  },
  pressed: {
    opacity: 0.75,
  },
  controlRow: {
    flexDirection: 'row',
    gap: 12,
  },
  controlBlock: {
    flex: 1,
    backgroundColor: '#0d1117',
    borderRadius: 12,
    padding: 12,
    borderWidth: 1,
    borderColor: '#21262d',
  },
  label: {
    color: '#8b949e',
    fontSize: 12,
    marginBottom: 8,
    textAlign: 'center',
  },
  stepper: {
    flexDirection: 'row',
    alignItems: 'center',
    justifyContent: 'space-between',
  },
  stepBtn: {
    width: 34,
    height: 34,
    borderRadius: 10,
    backgroundColor: '#21262d',
    alignItems: 'center',
    justifyContent: 'center',
  },
  stepBtnText: {
    color: '#f0f6fc',
    fontSize: 20,
    fontWeight: '600',
    lineHeight: 22,
  },
  stepValue: {
    color: '#f0f6fc',
    fontSize: 17,
    fontWeight: '700',
  },
});
