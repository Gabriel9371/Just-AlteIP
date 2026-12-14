# AjustaIP

Ferramenta para Windows que procura um host com a porta configurada no
`Banco.ini` e, quando encontra exatamente um candidato, atualiza o valor de
`IP` na secao `[BD]`.

## Uso

Sem argumentos, procura os arquivos padrao:

- `C:\Sistema\Banco.ini`
- `C:\MageLite\Banco.ini`

Para processar arquivos especificos, informe os caminhos como argumentos:

```text
ajustaip.exe "C:\Sistema\Banco.ini"
ajustaip.exe "C:\Sistema\Banco.ini" "C:\MageLite\Banco.ini"
```

O programa usa a chave `PORT` da secao `[BD]`, se existir; caso contrario,
usa a porta `3050`. O log `ajustaip.log` e gravado na pasta do executavel.

## O que acontece com o arquivo

Quando encontra um unico candidato, o programa troca somente o valor de `IP`.
Ele tenta criar uma copia com a extensao `.bak` e grava a alteracao primeiro em
um arquivo `.tmp`.

Codigos de saida: `0` sucesso ou nenhuma alteracao necessaria; `1` erro;
`2` mais de um candidato; `3` nenhum candidato encontrado.

## Atencao

A verificacao confirma apenas que a porta TCP aceita conexao; nao confirma a
identidade do servico nem que o host seja o servidor Firebird correto. Se o IP
atual responder nessa porta, o programa nao procura outro host. A busca se
limita as sub-redes IPv4 das interfaces locais; redes maiores que `/24` sao
limitadas a uma faixa `/24`.

Antes de executar, confirme que os candidatos pertencem a rede correta e
mantenha uma copia independente do `Banco.ini`. O codigo atual nao verifica
todos os erros ao criar o backup ou gravar o arquivo temporario.

## Compilacao

Com MinGW instalado, o comando indicado pelo codigo-fonte, ajustado ao nome
do arquivo presente no projeto, e:

```text
gcc -O2 -Wall -static -o ajustaip.exe main.c -lws2_32 -liphlpapi
```

Desenvolvido por D. Gabriel.
