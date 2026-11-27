"""
Detecção de leituras atípicas por desvio robusto, um histórico por grupo.

Grupos (cada um comparado só com o próprio histórico):
  - sensor: leituras automáticas do ESP32 (turbidez e vazão), a cada 30 min;
  - operador, por etapa da coleta: água tratada, água bruta, decantação etc.
    Cada etapa tem uma faixa própria (bruta ~40 NTU, tratada ~0,5 NTU).

Como decide: para cada parâmetro da leitura calcula a distância à mediana do
grupo em desvios absolutos medianos (MAD × 1,4826, equivalente ao desvio padrão
numa distribuição normal, mas sem ser puxado pelos próprios valores extremos).
Se algum parâmetro passa de 3,5, a leitura é atípica e o alerta diz qual
parâmetro e qual é a faixa habitual (5º a 95º percentil) do grupo.

O Isolation Forest foi testado antes desta versão e removido: com o histórico
pequeno de cada etapa, o corte de 5% não detectou turbidez tratada de 2,0 NTU
num histórico de 0,5 NTU, e o limiar padrão do método (score < -0,5) marcou
de 30% a 52% das leituras normais como atípicas.

Cuidados:
  - a leitura avaliada não entra no próprio histórico;
  - parâmetro em branco é ignorado (não vira 0);
  - colunas quase nunca preenchidas no grupo ficam de fora.
"""
import numpy as np

# Mínimo de leituras do grupo para comparar. O sensor gera ~48 por dia; o
# operador, bem menos, por isso um mínimo menor por etapa.
MIN_SENSOR = 30
MIN_OPERADOR = 20

# Janela do histórico: as leituras mais recentes do grupo.
JANELA = 500

# Distância mínima à mediana, em desvios robustos, para marcar como atípica.
Z_MIN = 3.5

# Coluna usada só se estiver preenchida em pelo menos esta fração do histórico.
PREENCHIMENTO_MIN = 0.5

FEATURES_SENSOR = ['turbidez_ntu', 'vazao_ls']
FEATURES_OPERADOR = [
    'turbidez_ntu', 'ph', 'cloro_residual_mgl', 'cor_uh',
    'turbidez_bruta_ntu', 'ph_bruto', 'cor_bruta_uh',
]

LIMITES_PORTARIA = {
    'turbidez_ntu':      (0.0,  5.0),
    'ph':                (6.0,  9.5),
    'cloro_residual_mgl':(0.2,  5.0),
    'cor_uh':            (0.0, 15.0),
}

NOMES = {
    'turbidez_ntu': ('Turbidez', 'NTU'), 'vazao_ls': ('Vazão', 'L/s'),
    'ph': ('pH', ''), 'cloro_residual_mgl': ('Cloro residual', 'mg/L'),
    'cor_uh': ('Cor aparente', 'uH'), 'turbidez_bruta_ntu': ('Turbidez bruta', 'NTU'),
    'ph_bruto': ('pH bruto', ''), 'cor_bruta_uh': ('Cor bruta', 'uH'),
}


def grupo_da_leitura(leitura):
    """(chave, rótulo, features, mínimo) do grupo a que a leitura pertence."""
    from monitoramento.models import LeituraSensor
    if leitura.origem == LeituraSensor.ORIGEM_SENSOR:
        return ('sensor', 'sensor'), 'leituras do sensor', FEATURES_SENSOR, MIN_SENSOR
    etapa = leitura.ponto_coleta or ''
    rotulo = leitura.etapa_rotulo.lower() if etapa else 'sem etapa'
    return ('operador', etapa), f'coletas de {rotulo}', FEATURES_OPERADOR, MIN_OPERADOR


def _historico(chave, leitura):
    from django.db.models import Q
    from monitoramento.models import LeituraSensor
    origem, etapa = chave
    qs = LeituraSensor.objects.exclude(horario=None).filter(origem=origem)
    if origem != 'sensor':
        qs = qs.filter(ponto_coleta=etapa) if etapa else qs.filter(Q(ponto_coleta='') | Q(ponto_coleta__isnull=True))
    if leitura.pk:
        qs = qs.exclude(pk=leitura.pk)
    return list(qs.order_by('-horario')[:JANELA])


def estatisticas(historico, features, minimo):
    """Mediana, desvio robusto e faixa habitual de cada coluna do grupo."""
    X = np.array([[np.nan if getattr(l, f, None) is None else float(getattr(l, f))
                   for f in features] for l in historico], dtype=float).reshape(-1, len(features))
    if len(X):
        X = X[~np.all(np.isnan(X), axis=1)]
    if len(X) < minimo:
        return None, len(X)

    cols = {}
    for i, f in enumerate(features):
        v = X[:, i][~np.isnan(X[:, i])]
        if len(v) < max(minimo, PREENCHIMENTO_MIN * len(X)):
            continue
        med = float(np.median(v))
        mad = float(np.median(np.abs(v - med)) * 1.4826)
        cols[f] = {
            'mediana': med,
            # Sem variação nenhuma (MAD 0), usa 10% da mediana como escala.
            'escala': mad or abs(med) * .1 or 1.0,
            'p05': float(np.percentile(v, 5)), 'p95': float(np.percentile(v, 95)),
        }
    return (cols or None), len(X)


def detectar(leitura, regras=True):
    """
    Retorna dict com:
      - anomalia: bool
      - alertas: list[str] — descrições legíveis
      - modo: 'desvio' (comparou com o histórico) | 'regras' (histórico curto)
      - grupo: rótulo do histórico usado (ex.: 'leituras do sensor')
      - n_amostras: tamanho desse histórico
      - desvio: maior distância à mediana, em desvios robustos (ou None)
    """
    # Os limites da Portaria só valem para a água tratada.
    alertas = _verificar_regras(leitura) if regras else []
    chave, rotulo, features, minimo = grupo_da_leitura(leitura)
    cols, n = estatisticas(_historico(chave, leitura), features, minimo)

    base = {'grupo': rotulo, 'n_amostras': n, 'minimo': minimo}
    if cols is None:
        return {**base, 'anomalia': bool(alertas), 'alertas': alertas, 'modo': 'regras', 'desvio': None}

    pior, zmax = None, 0.0
    for f, c in cols.items():
        v = getattr(leitura, f, None)
        if v is None:
            continue
        z = abs(float(v) - c['mediana']) / c['escala']
        if z > zmax:
            pior, zmax = f, z

    if pior is not None and zmax >= Z_MIN:
        c = cols[pior]
        nome, un = NOMES.get(pior, (pior, ''))
        v = float(getattr(leitura, pior))
        u = f' {un}' if un else ''
        sentido = 'acima' if v > c['mediana'] else 'abaixo'
        alertas.append(
            f"{nome} de {_br(v)}{u} bem {sentido} do habitual nas {n} {rotulo} anteriores "
            f"(normalmente entre {_br(c['p05'])} e {_br(c['p95'])}{u})"
        )

    return {**base, 'anomalia': bool(alertas), 'alertas': alertas, 'modo': 'desvio',
            'desvio': round(zmax, 1) if pior is not None else None}


def _br(x):
    """Número com vírgula decimal, sem zeros sobrando (6.0 → 6, 0.5 → 0,5)."""
    return f"{float(x):.2f}".rstrip('0').rstrip('.').replace('.', ',')


def _verificar_regras(leitura):
    alertas = []
    for campo, (minimo, maximo) in LIMITES_PORTARIA.items():
        valor = getattr(leitura, campo, None)
        if valor is None:
            continue
        valor = float(valor)
        if valor < minimo or valor > maximo:
            nome = {
                'turbidez_ntu':       'Turbidez tratada',
                'ph':                 'pH tratado',
                'cloro_residual_mgl': 'Cloro residual livre',
                'cor_uh':             'Cor aparente',
            }[campo]
            unidade = ('NTU' if 'turbidez' in campo else 'mg/L' if 'cloro' in campo
                       else 'uH' if 'cor' in campo else '')
            alertas.append(
                f"{nome}: {_br(valor)} fora do limite ({_br(minimo)} a {_br(maximo)} {unidade})"
                .replace("  ", " ").replace(" )", ")").strip()
            )

    # Variação brusca entre bruta e tratada
    if leitura.turbidez_bruta_ntu and leitura.turbidez_ntu:
        eficiencia = 1 - (leitura.turbidez_ntu / leitura.turbidez_bruta_ntu)
        if eficiencia < 0.5 and leitura.turbidez_bruta_ntu > 10:
            alertas.append(
                f"Eficiência de remoção de turbidez baixa: {eficiencia*100:.0f}% "
                f"(bruta {_br(leitura.turbidez_bruta_ntu)} NTU → tratada {_br(leitura.turbidez_ntu)} NTU)"
            )

    return alertas
