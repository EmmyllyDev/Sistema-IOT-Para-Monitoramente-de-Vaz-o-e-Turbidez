"""
Random Forest que prevê a dose ótima do jar test (D, em mg/L).

Não depende de feedback do operador. Cada jar test registrado no SIGUA já é
um exemplo rotulado:

    entrada  qualidade da água bruta naquele momento
             (turbidez, pH, cor e alcalinidade da água bruta)
    alvo     dose ótima encontrada no ensaio (dose_otima_mgl)

O modelo aprende a relação "água bruta → melhor dose" e, quando o jar test do
dia ainda não foi feito (ou está velho), prevê o D. O consumo continua pela
regra da ETA, M = D × Q / 1000, com Q vindo do sensor na calha Parshall.

O jar test sempre tem prioridade: a previsão é só para o intervalo entre um
ensaio e outro.
"""
from datetime import timedelta

import numpy as np

# Ensaios necessários para começar a prever. Abaixo disso a floresta só
# decora poucos pontos e o erro estimado não significa nada.
MIN_JAR_TESTS = 10

# Até quanto tempo antes/depois do jar test se busca a água bruta que o
# acompanha, quando o próprio registro do ensaio não trouxe esses valores.
JANELA_PAREAMENTO_H = 3

# Idade máxima da leitura de água bruta usada como entrada da previsão.
VALIDADE_BRUTA_H = 6

FEATURES = ['turbidez_bruta_ntu', 'ph_bruto', 'cor_bruta_uh', 'alcalinidade_bruta']
NOMES = {
    'turbidez_bruta_ntu': 'turbidez bruta',
    'ph_bruto': 'pH bruto',
    'cor_bruta_uh': 'cor bruta',
    'alcalinidade_bruta': 'alcalinidade bruta',
}

# Modelo em memória, refeito só quando entram jar tests novos.
_cache = {'chave': None, 'pacote': None}


def _bruta_de(leitura):
    return [getattr(leitura, f) for f in FEATURES]


def _bruta_proxima(qs, horario, janela_h):
    """Leitura de água bruta mais próxima de `horario`, dentro da janela."""
    janela = timedelta(hours=janela_h)
    candidatos = qs.exclude(turbidez_bruta_ntu=None).filter(
        horario__gte=horario - janela, horario__lte=horario + janela)
    melhor = None
    for c in candidatos:
        if melhor is None or abs(c.horario - horario) < abs(melhor.horario - horario):
            melhor = c
    return melhor


def montar_dataset():
    """Pares (água bruta, dose ótima) a partir dos jar tests registrados."""
    from monitoramento.models import LeituraSensor

    todas = LeituraSensor.objects.exclude(horario=None)
    X, y = [], []
    for jar in todas.exclude(dose_otima_mgl=None).order_by('horario'):
        if jar.turbidez_bruta_ntu is not None:
            linha = _bruta_de(jar)
        else:
            par = _bruta_proxima(todas, jar.horario, JANELA_PAREAMENTO_H)
            if par is None:
                continue  # ensaio sem água bruta conhecida não ensina nada
            linha = _bruta_de(par)
        X.append([np.nan if v is None else float(v) for v in linha])
        y.append(float(jar.dose_otima_mgl))
    return np.array(X, dtype=float).reshape(-1, len(FEATURES)), np.array(y, dtype=float)


def _treinar(X, y):
    from sklearn.ensemble import RandomForestRegressor
    from sklearn.impute import SimpleImputer
    from sklearn.model_selection import KFold, cross_val_predict
    from sklearn.pipeline import Pipeline

    # Coluna nunca preenchida (ex.: ninguém mede alcalinidade): vira 0 para
    # o imputador não descartá-la e as importâncias seguirem FEATURES.
    X = X.copy()
    X[:, np.all(np.isnan(X), axis=0)] = 0.0

    def novo():
        return Pipeline([
            # pH, cor ou alcalinidade às vezes ficam em branco: usa a mediana.
            ('imputer', SimpleImputer(strategy='median')),
            ('rf', RandomForestRegressor(n_estimators=200, min_samples_leaf=2,
                                         random_state=42)),
        ])

    # Erro médio absoluto em validação cruzada: quanto a previsão costuma
    # errar em ensaios que o modelo não viu. Vai no texto da sugestão.
    k = min(5, len(y))
    previsto = cross_val_predict(novo(), X, y,
                                 cv=KFold(n_splits=k, shuffle=True, random_state=42))
    mae = float(np.mean(np.abs(previsto - y)))

    modelo = novo().fit(X, y)
    importancias = dict(zip(FEATURES, modelo.named_steps['rf'].feature_importances_))
    return {'modelo': modelo, 'n': len(y), 'mae': mae, 'importancias': importancias}


def obter_modelo():
    """Modelo treinado com os jar tests atuais, ou None se ainda são poucos.

    Devolve também quantos ensaios válidos existem, para a tela dizer quantos
    faltam.
    """
    X, y = montar_dataset()
    n = len(y)
    if n < MIN_JAR_TESTS:
        return None, n

    chave = (n, float(y.sum()), float(np.nansum(X)))
    if _cache['chave'] != chave:
        _cache['pacote'] = _treinar(X, y)
        _cache['chave'] = chave
    return _cache['pacote'], n


def entrada_atual(leitura=None, agora=None):
    """Água bruta usada para prever: a da leitura, ou a mais recente."""
    from monitoramento.models import LeituraSensor

    if leitura is not None and leitura.turbidez_bruta_ntu is not None:
        return leitura
    qs = LeituraSensor.objects.exclude(horario=None).exclude(turbidez_bruta_ntu=None)
    if agora is not None:
        qs = qs.filter(horario__gte=agora - timedelta(hours=VALIDADE_BRUTA_H))
    return qs.order_by('-horario').first()


def prever_dose(leitura=None, agora=None):
    """
    Prevê a dose ótima de sulfato (mg/L) para a água bruta atual.

    Retorna:
        {'dose_mgl', 'n_jar_tests', 'mae', 'fator_principal',
         'fonte' (leitura de água bruta usada)}
        ou {'faltam': k, 'n_jar_tests': n} se ainda há poucos ensaios,
        ou None se não há água bruta recente para usar como entrada.
    """
    pacote, n = obter_modelo()
    if pacote is None:
        return {'faltam': MIN_JAR_TESTS - n, 'n_jar_tests': n}

    fonte = entrada_atual(leitura, agora)
    if fonte is None:
        return None

    x = np.array([[np.nan if v is None else float(v) for v in _bruta_de(fonte)]])
    dose = round(float(pacote['modelo'].predict(x)[0]), 1)
    principal = max(pacote['importancias'], key=pacote['importancias'].get)
    return {
        'dose_mgl': dose,
        'n_jar_tests': pacote['n'],
        'mae': round(pacote['mae'], 1),
        'fator_principal': NOMES[principal],
        'fonte': fonte,
    }
