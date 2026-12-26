// Helper functions for printing AST nodes
public func printAST(_ node: ASTNode) {
  var indent: String = ""

  func printGlobalNode(_ node: GlobalNode) {
    switch node {
    case .testDeclaration(let declaration, let explicitAccess, let modifiers, _, _):
      print("\(indent)TestDeclaration:")
      if let explicitAccess {
        print("\(indent)  Access: \(explicitAccess)")
      }
      if !modifiers.isEmpty {
        print("\(indent)  Forbidden modifiers: \(modifiers.joined(separator: ", "))")
      }
      withIndent {
        printGlobalNode(declaration)
      }

    case .usingDeclaration(let decl):
      let list: String
      if let items = decl.items {
        list = items.map { item in
          item.alias.map { "\(item.name) as \($0)" } ?? item.name
        }.joined(separator: ", ")
      } else {
        list = "*"
      }
      print("\(indent)UsingDeclaration: \(decl.specifier) { \(list) }")

    case .globalVariableDeclaration(let name, let type, let value, let mutable, let access, _, _):
      print("\(indent)GlobalVariableDeclaration:")
      print("\(indent)  Access: \(access)")
      print("\(indent)  Name: \(name)")
      print("\(indent)  Type: \(type ?? .identifier("(inferred)", span: .unknown))")
      print("\(indent)  Mutable: \(mutable)")
      print("\(indent)  Value:")
      withIndent {
        printExpression(value)
      }

    case .globalFunctionDeclaration(
      let name, let typeParameters, let parameters, let returnType, let body, let access, let isUnsafe, _, _):
      print("\(indent)GlobalFunctionDeclaration:")
      print("\(indent)  Access: \(access)")
      if isUnsafe {
        print("\(indent)  Unsafe: true")
      }
      print("\(indent)  Name: \(name)")
      print("\(indent)  TypeParameters:")
      for param in typeParameters {
        print("\(indent)    \(param)")
      }
      print("\(indent)  Parameters:")
      for param in parameters {
        let modStr = param.mutable ? "mutable " : ""
        print("\(indent)    \(modStr)\(param.name): \(param.type)")
      }
      print("\(indent)  ReturnType: \(returnType)")
      print("\(indent)  Body:")
      withIndent {
        withIndent {
          printExpression(body)
        }
      }

    case .globalStructDeclaration(let name, let typeParameters, let parameters, let isMutable, let sendability, let access, _, _):
      print("\(indent)StructDeclaration \(name)")
      print("\(indent)  Access: \(access)")
      print("\(indent)  Sendable: \(sendability.debugNote)")
      print("\(indent)  NominalMutable: \(isMutable)")
      if !typeParameters.isEmpty {
        print("\(indent)  TypeParameters: \(typeParameters)")
      }
      for param in parameters {
        print("\(indent)  \(param.name): \(param.type)")
        print("\(indent)  Mutable: \(param.mutable)")
        print("\(indent)  Access: \(param.access)")
      }

    case .globalEnumDeclaration(let name, let typeParameters, let cases, let sendability, let access, _, _, _):
      print("\(indent)EnumDeclaration \(name)")
      print("\(indent)  Access: \(access)")
      print("\(indent)  Sendable: \(sendability.debugNote)")
      if !typeParameters.isEmpty {
        print("\(indent)  TypeParameters: \(typeParameters)")
      }
      for enumCase in cases {
        print("\(indent)  Case \(enumCase.name)")
        for param in enumCase.parameters {
            print("\(indent)    \(param.name): \(param.type)")
        }
      }

    case .intrinsicFunctionDeclaration(let name, let typeParameters, let parameters, let returnType, let access, let isUnsafe, _, _):
      print("\(indent)IntrinsicFunctionDeclaration:")
      print("\(indent)  Access: \(access)")
      if isUnsafe {
        print("\(indent)  Unsafe: true")
      }
      print("\(indent)  Name: \(name)")
      print("\(indent)  TypeParameters: \(typeParameters)")
      print("\(indent)  Parameters:")
      for param in parameters {
        let modStr = param.mutable ? "mutable " : ""
        print("\(indent)    \(modStr)\(param.name): \(param.type)")
      }
      print("\(indent)  ReturnType: \(returnType)")

    case .foreignFunctionDeclaration(let name, let parameters, let returnType, _, _, let access, let isUnsafe, _, _):
      print("\(indent)ForeignFunctionDeclaration:")
      print("\(indent)  Access: \(access)")
      if isUnsafe {
        print("\(indent)  Unsafe: true")
      }
      print("\(indent)  Name: \(name)")
      print("\(indent)  Parameters:")
      for param in parameters {
        let modStr = param.mutable ? "mutable " : ""
        print("\(indent)    \(modStr)\(param.name): \(param.type)")
      }
      print("\(indent)  ReturnType: \(returnType)")

    case .intrinsicTypeDeclaration(let name, let typeParameters, let access, _, _):
        print("\(indent)IntrinsicTypeDeclaration \(name)")
        print("\(indent)  Access: \(access)")
        if !typeParameters.isEmpty {
          print("\(indent)  TypeParameters: \(typeParameters)")
        }

    case .foreignTypeDeclaration(let name, let fields, _, let sendability, let access, _, _):
        print("\(indent)ForeignTypeDeclaration \(name)")
        print("\(indent)  Access: \(access)")
        print("\(indent)  Sendable: \(sendability.debugNote)")
        if let fields {
          for field in fields {
            print("\(indent)  Field \(field.name): \(field.type)")
          }
        }
    case .foreignLetDeclaration(let name, let type, let mutable, _, _, let access, let isUnsafe, _, _):
        let mutLabel = mutable ? "mutable " : ""
        print("\(indent)ForeignLetDeclaration \(mutLabel)\(name)")
        print("\(indent)  Access: \(access)")
        if isUnsafe {
          print("\(indent)  Unsafe: true")
        }
    case .compileTimeLetDeclaration(let name, let type, _, let access, _, _):
        print("\(indent)CompileTimeLetDeclaration \(name)")
        print("\(indent)  Access: \(access)")
        print("\(indent)  Type: \(type)")
        print("\(indent)  Type: \(type)")

    case .givenDeclaration(let typeParams, let type, let methods, _):
      print("\(indent)GivenDeclaration:")
      if !typeParams.isEmpty {
        print("\(indent)  TypeParameters: \(typeParams)")
      }
      print("\(indent)  Type: \(type)")
      print("\(indent)  Methods:")
      withIndent {
        for method in methods {
          print("\(indent)MethodDeclaration:")
          print("\(indent)  Name: \(method.name)")
          withIndent {
            printExpression(method.body)
          }
        }
      }

    case .givenTraitDeclaration(let typeParams, let type, let trait, let methods, _):
      print("\(indent)GivenTraitDeclaration:")
      if !typeParams.isEmpty {
        print("\(indent)  TypeParameters: \(typeParams)")
      }
      print("\(indent)  Type: \(type)")
      print("\(indent)  Trait: \(trait)")
      print("\(indent)  Methods:")
      withIndent {
        for method in methods {
          print("\(indent)MethodDeclaration:")
          print("\(indent)  Name: \(method.name)")
          withIndent {
            printExpression(method.body)
          }
        }
      }

    case .intrinsicGivenDeclaration(let typeParams, let type, let methods, _):
      print("\(indent)IntrinsicGivenDeclaration:")
      if !typeParams.isEmpty {
        print("\(indent)  TypeParameters: \(typeParams)")
      }
      print("\(indent)  Type: \(type)")
      print("\(indent)  Methods:")
      withIndent {
        for method in methods {
            print("\(indent)IntrinsicMethodDeclaration:")
            print("\(indent)  Name: \(method.name)")
        }
      }

    case .traitDeclaration(let name, let isSendable, let typeParameters, let superTraits, let methods, let access, _, _):
      print("\(indent)TraitDeclaration: \(name)")
      print("\(indent)  Access: \(access)")
      if isSendable {
        print("\(indent)  Sendable: true")
      }
      if !typeParameters.isEmpty {
        print("\(indent)  TypeParameters: \(typeParameters)")
      }
      if !superTraits.isEmpty {
        let superTraitsDesc = superTraits.map { $0.description }
        print("\(indent)  SuperTraits: \(superTraitsDesc)")
      }
      if methods.isEmpty {
        print("\(indent)  Methods: (none)")
      } else {
        print("\(indent)  Methods:")
        withIndent {
          for m in methods {
            print("\(indent)    \(m.name)")
          }
        }
      }

    case .typeAliasDeclaration(let name, let typeParams, let targetType, let access, _, _):
      print("\(indent)TypeAliasDeclaration: \(name)")
      print("\(indent)  Access: \(access)")
      print("\(indent)  TargetType: \(targetType)")
    }
  }

  func printStatement(_ node: StatementNode) {
    switch node {
    case .variableDeclaration(let name, let type, let value, let mutable, _):
      print("\(indent)VariableDeclaration:")
      print("\(indent)  Name: \(name)")
      if let type = type {
        print("\(indent)  Type: \(type)")
      } else {
        print("\(indent)  Type: Inferred")
      }
      print("\(indent)  Mutable: \(mutable)")
      withIndent {
        printExpression(value)
      }

    case .tupleVariableDeclaration(let bindings, let value, _):
      print("\(indent)TupleVariableDeclaration:")
      for binding in bindings {
        let slot = binding.isDiscard ? "_" : binding.name
        print("\(indent)  Binding: \(slot)\(binding.mutable ? " (mutable)" : "")")
      }
      withIndent {
        printExpression(value)
      }

    case .assignment(let target, let op, let value, _):
      if let op {
        print("\(indent)Assignment: \(op)")
      } else {
        print("\(indent)Assignment:")
      }

      print("\(indent)  Target:")
      withIndent {
          withIndent {
             printExpression(target)
          }
      }

      print("\(indent)  Value:")
      withIndent {
        withIndent {
          printExpression(value)
        }
      }

    case .expression(let expr, _):
      printExpression(expr)

    case .return(let value, _):
      print("\(indent)Return:")
      if let value {
        withIndent {
          printExpression(value)
        }
      }

    case .break:
      print("\(indent)Break")

    case .continue:
      print("\(indent)Continue")

    case .deferStatement(let expression, _):
      print("\(indent)Defer:")
      withIndent {
        printExpression(expression)
      }
    }
  }

  func printExpression(_ node: ExpressionNode) {
    switch node {
    case .integerLiteral(let value):
      print("\(indent)IntegerLiteral: \(value)")
    case .floatLiteral(let value):
      print("\(indent)FloatLiteral: \(value)")
    case .stringLiteral(let str):
      print("\(indent)StringLiteral: \(str)")
    case .runeLiteral(let str):
      print("\(indent)RuneLiteral: '\(str)'")
    case .interpolatedString(let parts, _):
      print("\(indent)InterpolatedString:")
      withIndent {
        for part in parts {
          switch part {
          case .literal(let value):
            print("\(indent)Literal: \(value)")
          case .expression(let expr):
            print("\(indent)Expression:")
            withIndent {
              printExpression(expr)
            }
          }
        }
      }
    case .booleanLiteral(let value):
      print("\(indent)BoolLiteral: \(value)")
    case .expectExpression(let condition, let message, let file, let line, let column, _):
      print("\(indent)ExpectExpression:")
      print("\(indent)  Location: \(file):\(line):\(column)")
      withIndent {
        printExpression(condition)
        if let message {
          print("\(indent)Message:")
          withIndent {
            printExpression(message)
          }
        }
      }
    case .nullLiteral:
      print("\(indent)NullLiteral")
    case .castExpression(let type, let expr, _):
      print("\(indent)CastExpression: expr as \(type)")
      withIndent {
        printExpression(expr)
      }
    case .collectionLiteral(let elements, _):
      print("\(indent)CollectionLiteral:")
      withIndent {
        for element in elements {
          printExpression(element)
        }
      }
    case .dictLiteral(let entries, _):
      print("\(indent)DictLiteral:")
      withIndent {
        for entry in entries {
          print("\(indent)Entry:")
          withIndent {
            print("\(indent)Key:")
            withIndent {
              printExpression(entry.key)
            }
            print("\(indent)Value:")
            withIndent {
              printExpression(entry.value)
            }
          }
        }
      }
    case .emptyLiteral:
      print("\(indent)EmptyLiteral")
    case .identifier(let name):
      print("\(indent)Identifier: \(name)")
    case .blockExpression(let statements, let tailExpression, _):
      print("\(indent)BlockExpression:")
      withIndent {
        for statement in statements {
          printStatement(statement)
        }
        if let tailExpression {
          print("\(indent)TailExpression:")
          withIndent {
            printExpression(tailExpression)
          }
        }
      }

    case .unsafeExpression(let block, _):
      print("\(indent)UnsafeExpression:")
      withIndent {
        printExpression(block)
      }
    case .lockedExpression(let subject, let name, let body, _):
      print("\(indent)LockedExpression: \(name)")
      withIndent {
        printExpression(subject)
        printExpression(body)
      }
    case .arithmeticExpression(let left, let op, let right, _):
      print("\(indent)ArithmeticExpression:")
      withIndent {
        printExpression(left)
        print("\(indent)Operator: \(op)")
        printExpression(right)
      }
    case .comparisonExpression(let left, let op, let right, _):
      print("\(indent)ComparisonExpression:")
      withIndent {
        printExpression(left)
        print("\(indent)Operator: \(op)")
        printExpression(right)
      }
    case .identityExpression(let left, let op, let right, _):
      print("\(indent)IdentityExpression:")
      withIndent {
        printExpression(left)
        print("\(indent)Operator: \(op)")
        printExpression(right)
      }
    case .comparisonChainExpression(let operands, let operators, _):
      print("\(indent)ComparisonChainExpression:")
      withIndent {
        for (index, operand) in operands.enumerated() {
          print("\(indent)Operand \(index):")
          withIndent {
            printExpression(operand)
          }
          if index < operators.count {
            print("\(indent)Operator \(index): \(operators[index])")
          }
        }
      }
    case .ifExpression(let condition, let thenBranch, let elseBranch, _):
      print("\(indent)IfExpression:")
      print("\(indent)  Condition:")
      withIndent {
        withIndent {
          printExpression(condition)
        }
      }
      print("\(indent)  ThenBranch:")
      withIndent {
        withIndent {
          printExpression(thenBranch)
        }
      }
      if let elseBranch = elseBranch {
        print("\(indent)  ElseBranch:")
        withIndent {
          withIndent {
            printExpression(elseBranch)
          }
        }
      }
    case .isExpression(let subject, let pattern, _):
      print("\(indent)IsExpression:")
      print("\(indent)  Subject:")
      withIndent {
        withIndent {
          printExpression(subject)
        }
      }
      print("\(indent)  Pattern: \(pattern)")
    case .whileExpression(let condition, let body, _):
      print("\(indent)WhileExpression:")
      print("\(indent)  Condition:")
      withIndent {
        withIndent {
          printExpression(condition)
        }
      }
      print("\(indent)  Body:")
      withIndent {
        withIndent {
          printExpression(body)
        }
      }
    case .isNotExpression(let subject, let pattern, _):
      print("\(indent)IsNotExpression:")
      print("\(indent)  Subject:")
      withIndent {
        withIndent {
          printExpression(subject)
        }
      }
      print("\(indent)  Pattern: \(pattern)")
    case .subscriptExpression(let base, let arguments, _):
      print("\(indent)Subscript:")
      print("\(indent)  Base:")
      withIndent {
          withIndent {
              printExpression(base)
          }
      }
      print("\(indent)  Arguments:")
      withIndent {
          withIndent {
              for arg in arguments {
                  printExpression(arg)
              }
          }
      }
    case .whenExpression(let subject, let cases, _):
      print("\(indent)Match:")
      print("\(indent)  Subject:")
      withIndent { withIndent { printExpression(subject) } }
      print("\(indent)  Cases:")
      withIndent {
          for c in cases {
              print("\(indent)  Case Pattern: \(c.pattern)")
              print("\(indent)  Body:")
              withIndent { withIndent { printExpression(c.body) } }
          }
      }

    case .call(let callee, let arguments, _):
      print("\(indent)Call:")
      print("\(indent)  Callee:")
      withIndent {
        printExpression(callee)
      }
      print("\(indent)  Arguments:")
      withIndent {
        withIndent {
          for arg in arguments {
            if let expr = arg.expression {
              printExpression(expr)
            } else {
              print("\(indent)...")
            }
          }
        }
      }
    case .bitwiseExpression(let left, let op, let right, _):
      print("\(indent)BitwiseExpression:")
      withIndent {
        printExpression(left)
        print("\(indent)Operator: \(op)")
        printExpression(right)
      }
    case .bitwiseNotExpression(let operand, _):
      print("\(indent)BitwiseNotExpression:")
      withIndent {
        printExpression(operand)
      }

    case .addressOfExpression(let expr, let mutable, _):
      print("\(indent)AddressOfExpression\(mutable ? " mutable" : ""):")
      withIndent {
        printExpression(expr)
      }
    case .andExpression(let left, let right, _):
      print("\(indent)AndExpression:")
      withIndent {
        print("\(indent)Left:")
        withIndent {
          printExpression(left)
        }
        print("\(indent)Right:")
        withIndent {
          printExpression(right)
        }
      }

    case .orExpression(let left, let right, _):
      print("\(indent)OrExpression:")
      withIndent {
        print("\(indent)Left:")
        withIndent {
          printExpression(left)
        }
        print("\(indent)Right:")
        withIndent {
          printExpression(right)
        }
      }

    case .notExpression(let expr, _):
      print("\(indent)NotExpression:")
      withIndent {
        printExpression(expr)
      }

    case .unaryMinusExpression(let expr, _):
      print("\(indent)UnaryMinusExpression:")
      withIndent {
        printExpression(expr)
      }

    case .derefExpression(let expr, _):
      print("\(indent)DerefExpression:")
      withIndent {
        printExpression(expr)
      }

    case .unsafeDerefExpression(let expr, _):
      print("\(indent)UnsafeDerefExpression:")
      withIndent {
        printExpression(expr)
      }

    case .ptrExpression(let expr, let mutable, _):
      print("\(indent)PtrExpression\(mutable ? " mutable" : ""):")
      withIndent {
        printExpression(expr)
      }

    case .upgradeExpr(let expr, _):
      print("\(indent)UpgradeExpr:")
      withIndent {
        printExpression(expr)
      }

    case .genericMethodCall(let base, let methodTypeArgs, let methodName, let arguments, _):
      let typeArgsStr = methodTypeArgs.map { "\($0)" }.joined(separator: ", ")
      print("\(indent)GenericMethodCall: .[\(typeArgsStr)]\(methodName)")
      print("\(indent)  Base:")
      withIndent {
        printExpression(base)
      }
      print("\(indent)  Arguments:")
      withIndent {
        withIndent {
          for arg in arguments {
            if let expr = arg.expression {
              printExpression(expr)
            } else {
              print("\(indent)...")
            }
          }
        }
      }

    case .qualifiedMethodCall(let base, let trait, let methodName, let arguments, _):
      print("\(indent)QualifiedMethodCall: (\(trait)).\(methodName)")
      print("\(indent)  Base:")
      withIndent {
        printExpression(base)
      }
      print("\(indent)  Arguments:")
      withIndent {
        withIndent {
          for arg in arguments {
            if let expr = arg.expression {
              printExpression(expr)
            } else {
              print("\(indent)...")
            }
          }
        }
      }

    case .qualifiedGenericMethodCall(let base, let trait, let methodTypeArgs, let methodName, let arguments, _):
      let typeArgsStr = methodTypeArgs.map { "\($0)" }.joined(separator: ", ")
      print("\(indent)QualifiedGenericMethodCall: (\(trait)).\(methodName)[\(typeArgsStr)]")
      print("\(indent)  Base:")
      withIndent {
        printExpression(base)
      }
      print("\(indent)  Arguments:")
      withIndent {
        withIndent {
          for arg in arguments {
            if let expr = arg.expression {
              printExpression(expr)
            } else {
              print("\(indent)...")
            }
          }
        }
      }

    case .genericInstantiation(let base, let args, _):
      print("\(indent)GenericInstantiation: \(base)")
      print("\(indent)  Args: \(args)")
      
    case .staticMethodCall(let typeName, let typeArgs, let methodName, let arguments, _):
      let typeArgsStr = typeArgs.isEmpty ? "" : "[\(typeArgs.map { "\($0)" }.joined(separator: ", "))]"
      print("\(indent)StaticMethodCall: \(typeArgsStr)\(typeName).\(methodName)")
      print("\(indent)  Arguments:")
      withIndent {
        withIndent {
          for arg in arguments {
            if let expr = arg.expression {
              printExpression(expr)
            } else {
              print("\(indent)...")
            }
          }
        }
      }

    case .typeReference(let typeNode, _):
      print("\(indent)TypeReference: \(typeNode)")

    case .typedStaticMethodCall(let base, let methodName, let methodTypeArgs, let arguments, _):
      let typeArgsStr = methodTypeArgs.isEmpty ? "" : "[\(methodTypeArgs.map { "\($0)" }.joined(separator: ", "))]"
      print("\(indent)TypedStaticMethodCall: (\(base)).\(methodName)\(typeArgsStr)")
      print("\(indent)  Arguments:")
      withIndent {
        withIndent {
          for arg in arguments {
            if let expr = arg.expression {
              printExpression(expr)
            } else {
              print("\(indent)...")
            }
          }
        }
      }
    
    case .forExpression(let pattern, let iterable, let body, let guardExpr, _):
      print("\(indent)ForExpression:")
      print("\(indent)  Pattern: \(pattern.description)")
      print("\(indent)  Iterable:")
      withIndent {
        withIndent {
          printExpression(iterable)
        }
      }
      if let guardExpr {
        print("\(indent)  Guard:")
        withIndent {
          withIndent {
            printExpression(guardExpr)
          }
        }
      }
      print("\(indent)  Body:")
      withIndent {
        withIndent {
          printExpression(body)
        }
      }
    
    case .rangeExpression(let op, let left, let right, _):
      print("\(indent)RangeExpression: \(op)")
      if let l = left {
        print("\(indent)  Left:")
        withIndent {
          withIndent {
            printExpression(l)
          }
        }
      }
      if let r = right {
        print("\(indent)  Right:")
        withIndent {
          withIndent {
            printExpression(r)
          }
        }
      }
      
    case .lambdaExpression(let parameters, let returnType, let body, _):
      let paramsStr = parameters.map { param in
        if let type = param.type {
          return "\(param.name) \(type)"
        } else {
          return param.name
        }
      }.joined(separator: ", ")
      let returnStr = returnType.map { " \($0)" } ?? ""
      print("\(indent)LambdaExpression: (\(paramsStr))\(returnStr) =>")
      print("\(indent)  Body:")
      withIndent {
        withIndent {
          printExpression(body)
        }
      }
      
    case .implicitMemberExpression(let memberName, let arguments, _):
      print("\(indent)ImplicitMemberExpression: .\(memberName)")
      if !arguments.isEmpty {
        print("\(indent)  Arguments:")
        withIndent {
          withIndent {
            for arg in arguments {
              if let expr = arg.expression {
                printExpression(expr)
              } else {
                print("\(indent)...")
              }
            }
          }
        }
      }

    case .orElseExpression(let operand, let defaultExpr, _):
      print("\(indent)OrElseExpression:")
      print("\(indent)  Operand:")
      withIndent {
        withIndent {
          printExpression(operand)
        }
      }
      print("\(indent)  Default:")
      withIndent {
        withIndent {
          printExpression(defaultExpr)
        }
      }

    case .andThenExpression(let operand, let transformExpr, _):
      print("\(indent)AndThenExpression:")
      print("\(indent)  Operand:")
      withIndent {
        withIndent {
          printExpression(operand)
        }
      }
      print("\(indent)  Transform:")
      withIndent {
        withIndent {
          printExpression(transformExpr)
        }
      }

    case .orReturnExpression(let operand, _):
      print("\(indent)OrReturnExpression:")
      print("\(indent)  Operand:")
      withIndent {
        withIndent {
          printExpression(operand)
        }
      }

    case .flowReceiver:
      print("\(indent)FlowReceiver: <elided>")

    case .flowChainExpression(let chain, _):
      print("\(indent)FlowChainExpression:")
      withIndent {
        withIndent {
          printExpression(chain)
        }
      }

    case .flowBindExpression(let name, let body, _):
      print("\(indent)FlowBindExpression: let \(name) in")
      withIndent {
        withIndent {
          printExpression(body)
        }
      }

    case .memberPath(let base, let path, _):
      print("\(indent)MemberPath: .\(path.joined(separator: "."))")
      print("\(indent)  Base:")
      withIndent {
        withIndent {
          printExpression(base)
        }
      }
    }
  }

  func withIndent(_ body: () -> Void) {
    let oldIndent = indent
    indent += "  "
    body()
    indent = oldIndent
  }

  switch node {
  case .program(let globalNodes):
    print("\(indent)Program:")
    withIndent {
      for node in globalNodes {
        printGlobalNode(node)
      }
    }
  }
}
