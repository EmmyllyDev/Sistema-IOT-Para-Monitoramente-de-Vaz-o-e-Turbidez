from monitoramento.ia.modelo_dosagem import prever_dose, MIN_JAR_TESTS
from monitoramento.ia.detector_anomalias import detectar
from monitoramento.dosagem import (calcular as calcular_dosagem, consumo_kg_h,
                                   fonte_vazao, _agora)


def _br(x):
    """Número no formato brasileiro (vírgula decimal)."""
    return f"{x:g}".replace('.', ',')


def _n(x, casas):
    """Número com casas fixas e vírgula decimal, como no resto do painel."""
    return f"{x:.{casas}f}".replace('.', ',')


def _sugestao(valor, mensagem, modo, modo_label, status='info'):
    return {
        'parametro': 'Dosagem de coagulante',
        'valor': valor,
        'status': status,
        'mensagem': mensagem,
        'modo': modo,
        'modo_label': modo_label,
    }


def _texto_formula(dose_mgl, vazao_ls, quando_q):
    return (f"M = D × Q / 1000 = {_br(dose_mgl)} mg/L × {_br(round(vazao_ls * 3.6, 1))} m³/h / 1000; "
            f"vazão do sensor: {_br(vazao_ls)} L/s em {quando_q:%d/%m %H:%M}.")


def _sugestao_dosagem(leitura):
    """Consumo de sulfato pela regra da ETA: M = D × Q / 1000.

    Ordem de prioridade para D:
      1. jar test válido (menos de 24 h);
      2. dose prevista pelo Random Forest, treinado com os jar tests já
         registrados e a água bruta de cada ensaio;
      3. último jar test, mesmo antigo, com aviso.
    Q é sempre a vazão enviada pelo sensor na calha Parshall.
    """
    d = calcular_dosagem(leitura)
    fq = fonte_vazao(leitura)

    # 1. Jar test válido
    if d and not d['jar_antigo']:
        ph = f" (pH ótimo {_br(d['ph_otimo'])})" if d['ph_otimo'] is not None else ''
        if d['consumo_kg_h'] is None:
            return _sugestao(f"{_br(d['dose_mgl'])} mg/L (jar test)",
                             f"Dose do jar test de {d['jar_quando']:%d/%m %H:%M}{ph}. "
                             'Sem vazão do sensor para converter em kg/h.',
                             'jar_test', 'Jar test')
        return _sugestao(f"{_br(d['consumo_kg_h'])} kg/h de sulfato de alumínio",
                         f"Dose do jar test de {d['jar_quando']:%d/%m %H:%M}{ph}. "
                         + _texto_formula(d['dose_mgl'], fq.vazao_ls, fq.horario),
                         'jar_test', 'Jar test × vazão')

    # 2. Random Forest
    p = prever_dose(leitura, _agora())
    aviso_jar = (f" Último jar test em {d['jar_quando']:%d/%m %H:%M}, com mais de 24 h: "
                 'refaça o ensaio para confirmar.' if d else
                 ' Faça um jar test para confirmar.')
    if p and 'dose_mgl' in p:
        base = (f"Dose prevista pelo Random Forest: {_br(p['dose_mgl'])} mg/L, a partir da água bruta de "
                f"{p['fonte'].horario:%d/%m %H:%M}. Modelo treinado com {p['n_jar_tests']} jar tests "
                f"(erro médio de ±{_br(p['mae'])} mg/L; fator de maior peso: {p['fator_principal']}). ")
        if fq is None:
            return _sugestao(f"{_br(p['dose_mgl'])} mg/L (previsto)",
                             base + 'Sem vazão do sensor para converter em kg/h.' + aviso_jar,
                             'ml', 'Random Forest', 'alerta')
        m = round(consumo_kg_h(p['dose_mgl'], fq.vazao_ls), 1)
        return _sugestao(f"{_br(m)} kg/h de sulfato de alumínio",
                         base + _texto_formula(p['dose_mgl'], fq.vazao_ls, fq.horario) + aviso_jar,
                         'ml', 'Random Forest × vazão', 'alerta')

    if p and 'faltam' in p:
        falta = (f" O Random Forest começa a prever a dose depois de {MIN_JAR_TESTS} jar tests "
                 f"com água bruta registrada (faltam {p['faltam']}).")
    else:
        falta = ' Registre a água bruta para o Random Forest prever a dose.'

    # 3. Jar test antigo
    if d:
        if d['consumo_kg_h'] is None:
            return _sugestao(f"{_br(d['dose_mgl'])} mg/L (jar test antigo)",
                             'Sem vazão do sensor para converter em kg/h.' + aviso_jar + falta,
                             'jar_test', 'Jar test', 'alerta')
        return _sugestao(f"{_br(d['consumo_kg_h'])} kg/h de sulfato de alumínio",
                         _texto_formula(d['dose_mgl'], fq.vazao_ls, fq.horario) + aviso_jar + falta,
                         'jar_test', 'Jar test × vazão', 'alerta')

    return _sugestao('Sem jar test',
                     'Registre o resultado do jar test (dose ótima em mg/L) para calcular o consumo '
                     'de sulfato pela regra M = D × Q / 1000.' + falta,
                     'regra', 'Jar test × vazão')


def _sugestao_anomalia(r, alerta):
    """Card de leitura atípica: valor muito longe do habitual da mesma etapa."""
    if 'habitual' not in alerta:
        # Regra fixa que não é limite de parâmetro (ex.: eficiência de remoção).
        return {
            'parametro': 'Remoção de turbidez',
            'valor': 'Eficiência baixa',
            'status': 'alerta',
            'mensagem': alerta,
            'modo': 'regras',
            'modo_label': 'Verificação por regras',
            'tipo': 'anomalia',
        }
    return {
        'parametro': 'Leitura atípica',
        'valor': 'Fora do habitual',
        'status': 'alerta',
        'mensagem': alerta,
        'modo': 'desvio',
        'modo_label': f"Comparada com {r['n_amostras']} {r['grupo']}",
        'tipo': 'anomalia',
    }


def gerar_sugestoes(leitura):
    sugestoes = []

    # Amostra de etapa intermediária ou de água bruta: os limites da
    # Portaria 888 são da água tratada e não se aplicam. Mostra só a
    # dosagem, sem alerta falso de "fora do padrão".
    if not leitura.avalia_portaria:
        sugestoes.append({
            'parametro': 'Etapa da coleta',
            'valor': leitura.etapa_rotulo,
            'status': 'info',
            'mensagem': (
                f'Amostra coletada na etapa de {leitura.etapa_rotulo.lower()}. '
                'Os limites da Portaria GM/MS nº 888/2021 valem para a água tratada, '
                'por isso esta leitura não é avaliada quanto à conformidade.'
            ),
        })
        # Fora da Portaria, mas comparada com o histórico da mesma etapa:
        # uma água bruta muito mais turva que o habitual pede atenção.
        anomalia = detectar(leitura, regras=False)
        if anomalia['anomalia']:
            sugestoes.append(_sugestao_anomalia(anomalia, anomalia['alertas'][0]))
        sugestao = _sugestao_dosagem(leitura)
        if sugestao:
            sugestoes.append(sugestao)
        return sugestoes

    # Detecção de anomalias
    resultado_anomalia = detectar(leitura)
    if resultado_anomalia['anomalia']:
        for alerta in resultado_anomalia['alertas']:
            # "Fora do limite" já aparece no card do próprio parâmetro abaixo.
            if 'fora do limite' in alerta:
                continue
            sugestoes.append(_sugestao_anomalia(resultado_anomalia, alerta))

    # Dosagem de coagulante pela regra da ETA (jar test × vazão)
    sugestao = _sugestao_dosagem(leitura)
    if sugestao:
        sugestoes.append(sugestao)

    # Turbidez — opcional desde que o sensor ultrassônico passou a enviá-la
    if leitura.turbidez_ntu is not None:
        if leitura.turbidez_ntu > 5.0:
            sugestoes.append({
                'parametro': 'Turbidez',
                'valor': f'{_n(leitura.turbidez_ntu, 2)} NTU',
                'status': 'critico',
                'mensagem': (
                    f'Turbidez de {_n(leitura.turbidez_ntu, 2)} NTU está acima do limite de 5,0 NTU (Portaria 888/2021). '
                    'Verifique a dosagem de coagulante (sulfato de alumínio) e inspecione os filtros.'
                ),
            })
        elif leitura.turbidez_ntu > 1.0:
            sugestoes.append({
                'parametro': 'Turbidez',
                'valor': f'{_n(leitura.turbidez_ntu, 2)} NTU',
                'status': 'alerta',
                'mensagem': (
                    f'Turbidez de {_n(leitura.turbidez_ntu, 2)} NTU está elevada. '
                    'Considere aumentar a dosagem de coagulante e intensifique o monitoramento nas próximas coletas.'
                ),
            })
        else:
            sugestoes.append({
                'parametro': 'Turbidez',
                'valor': f'{_n(leitura.turbidez_ntu, 2)} NTU',
                'status': 'ok',
                'mensagem': 'Turbidez dentro do padrão aceitável.',
            })

    # pH
    if leitura.ph is not None:
        if leitura.ph < 6.0:
            sugestoes.append({
                'parametro': 'pH',
                'valor': f'{_n(leitura.ph, 2)}',
                'status': 'critico',
                'mensagem': (
                    f'pH de {_n(leitura.ph, 2)} está abaixo do mínimo permitido (6,0). '
                    'Aplique cal hidratada para elevar o pH à faixa de 6,0 – 9,5.'
                ),
            })
        elif leitura.ph > 9.5:
            sugestoes.append({
                'parametro': 'pH',
                'valor': f'{_n(leitura.ph, 2)}',
                'status': 'critico',
                'mensagem': (
                    f'pH de {_n(leitura.ph, 2)} está acima do máximo permitido (9,5). '
                    'Aplique CO₂ ou ácido para reduzir o pH à faixa de 6,0 – 9,5.'
                ),
            })
        else:
            sugestoes.append({
                'parametro': 'pH',
                'valor': f'{_n(leitura.ph, 2)}',
                'status': 'ok',
                'mensagem': 'pH dentro da faixa permitida (6,0 – 9,5).',
            })

    # Cloro residual livre
    if leitura.cloro_residual_mgl is not None:
        if leitura.cloro_residual_mgl < 0.2:
            sugestoes.append({
                'parametro': 'Cloro residual',
                'valor': f'{_n(leitura.cloro_residual_mgl, 2)} mg/L',
                'status': 'critico',
                'mensagem': (
                    f'Cloro residual de {_n(leitura.cloro_residual_mgl, 2)} mg/L está abaixo do mínimo (0,2 mg/L). '
                    'Realize recloração imediata para garantir a desinfecção da água distribuída.'
                ),
            })
        elif leitura.cloro_residual_mgl > 5.0:
            sugestoes.append({
                'parametro': 'Cloro residual',
                'valor': f'{_n(leitura.cloro_residual_mgl, 2)} mg/L',
                'status': 'critico',
                'mensagem': (
                    f'Cloro residual de {_n(leitura.cloro_residual_mgl, 2)} mg/L está acima do limite máximo (5,0 mg/L). '
                    'Reduza a dosagem de cloro para evitar riscos à saúde.'
                ),
            })
        else:
            sugestoes.append({
                'parametro': 'Cloro residual',
                'valor': f'{_n(leitura.cloro_residual_mgl, 2)} mg/L',
                'status': 'ok',
                'mensagem': 'Cloro residual dentro da faixa permitida (0,2 – 5,0 mg/L).',
            })

    # Cor aparente
    if leitura.cor_uh is not None:
        if leitura.cor_uh > 15.0:
            sugestoes.append({
                'parametro': 'Cor aparente',
                'valor': f'{_n(leitura.cor_uh, 1)} uH',
                'status': 'critico',
                'mensagem': (
                    f'Cor aparente de {_n(leitura.cor_uh, 1)} uH está acima do limite de 15 uH. '
                    'Verifique o processo de coagulação/floculação e a eficiência dos filtros.'
                ),
            })
        else:
            sugestoes.append({
                'parametro': 'Cor aparente',
                'valor': f'{_n(leitura.cor_uh, 1)} uH',
                'status': 'ok',
                'mensagem': 'Cor aparente dentro do padrão permitido (≤ 15 uH).',
            })

    # Coliformes totais
    if leitura.coliformes_ufc is not None:
        if leitura.coliformes_ufc > 0:
            sugestoes.append({
                'parametro': 'Coliformes totais',
                'valor': f'{_n(leitura.coliformes_ufc, 0)} UFC/100mL',
                'status': 'critico',
                'mensagem': (
                    f'Presença de coliformes totais detectada ({_n(leitura.coliformes_ufc, 0)} UFC/100mL). '
                    'Notifique o responsável técnico imediatamente, reforce a desinfecção e colete nova amostra confirmatória.'
                ),
            })
        else:
            sugestoes.append({
                'parametro': 'Coliformes totais',
                'valor': '0 UFC/100mL',
                'status': 'ok',
                'mensagem': 'Ausência de coliformes totais. Resultado dentro do padrão.',
            })

    # Evento crítico — múltiplos parâmetros fora do padrão
    # Conta parâmetros da portaria, não cards: a anomalia não é um parâmetro.
    n_criticos = sum(1 for s in sugestoes if s['status'] == 'critico' and s.get('tipo') != 'anomalia')
    if n_criticos >= 2:
        sugestoes.insert(0, {
            'parametro': 'Evento crítico',
            'valor': f'{n_criticos} parâmetros',
            'status': 'critico',
            'mensagem': (
                f'{n_criticos} parâmetros fora do padrão foram identificados simultaneamente. '
                'Acione o responsável técnico da ETA imediatamente e suspenda a distribuição se necessário.'
            ),
        })

    return sugestoes
